#!/usr/bin/env python3
"""
PS5 Remote Range Bridge + FUSE Virtual Mount (/mnt/ps5_game/)
Allows Antigravity CLI inside Codespaces to inspect and read ANY running PS5 game
file on-demand with Smart 256KB Block Caching and ZERO full-game transfer.
"""
import atexit
import errno
import hashlib
import json
import os
import shutil
import socket
import stat
import struct
import subprocess
import threading
import time
from collections import OrderedDict
from typing import Dict, List, Optional, Tuple

try:
    from fuse import FUSE, FuseOSError, Operations
except ImportError:
    FUSE = None
    FuseOSError = OSError
    Operations = object


BLOCK_SIZE = 256 * 1024  # 256 KB smart cache block
CACHE_ROOT = "/tmp/ps5_cache"
MOUNT_POINT = "/mnt/ps5_game"
PKG_MOUNT_POINT = "/mnt/ps5_pkg"
MAX_PKG_MEM_BLOCKS = 64  # Up to 16 MB RAM LRU cache; 0 bytes written to disk


def recv_exact(sock: socket.socket, n: int) -> bytes:
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise ConnectionError("PS5 bridge socket closed")
        buf.extend(chunk)
    return bytes(buf)


class PS5ReverseBridge:
    """Listens on TCP :9001 for arabi_hub.elf outbound reverse connection."""

    def __init__(self, host: str = "0.0.0.0", port: int = 9001):
        self.host = host
        self.port = port
        self._lock = threading.Lock()
        self._sock: Optional[socket.socket] = None
        self._sock_gen = 0
        self.connected = False
        self.title_id = ""
        self.ps5_ip = ""
        self.hub_version = ""
        self.hub_build = 0
        self.hub_pid = 0
        self._auto_update_attempted = False
        self._auto_update_notified_build = 0
        self.tree: Dict[str, int] = {}  # "/rel/path" -> size (bytes), -1 for dir
        self.dirs: Dict[str, List[str]] = {"/": []}
        self.pkg_files: Dict[str, int] = {}  # "/app.pkg", "/patch.pkg" -> size (bytes)
        self.pkg_stat: dict = {}
        self.bytes_pulled = 0
        self.pkg_bytes_pulled = 0
        self.bytes_pushed = 0
        self.last_seen = 0.0
        self._connected_at = 0.0
        self.mount_active = False
        self.pkg_mount_active = False
        self._pkg_cache: OrderedDict[Tuple[str, int], bytes] = OrderedDict()
        self._pkg_cache_lock = threading.Lock()
        self._mounted_title_id = ""
        self._pkg_mounted_title_id = ""
        self._streaming_active = False
        self.transfer_state = {
            "active": False,
            "mode": "",
            "active_file": "",
            "bytes_done": 0,
            "bytes_total": 0,
            "speed_mbps": 0.0,
        }
        atexit.register(self.cleanup_mounts)
        self._server_thread = threading.Thread(target=self._accept_loop, daemon=True)
        self._server_thread.start()
        self._heartbeat_thread = threading.Thread(target=self._heartbeat_loop, daemon=True)
        self._heartbeat_thread.start()

    @staticmethod
    def _tune_stream_socket(sock: socket.socket):
        try:
            sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        except OSError:
            pass
        for opt_name in ("SO_SNDBUF", "SO_RCVBUF"):
            opt = getattr(socket, opt_name, None)
            if opt is None:
                continue
            for buf_sz in (1024 * 1024, 512 * 1024, 256 * 1024):
                try:
                    sock.setsockopt(socket.SOL_SOCKET, opt, buf_sz)
                    break
                except OSError:
                    continue

    @staticmethod
    def _enable_keepalive(sock: socket.socket):
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_KEEPALIVE, 1)
        for opt_name, val in (("TCP_KEEPIDLE", 30), ("TCP_KEEPINTVL", 10), ("TCP_KEEPCNT", 4)):
            opt = getattr(socket, opt_name, None)
            if opt is not None:
                try:
                    sock.setsockopt(socket.IPPROTO_TCP, opt, val)
                except OSError:
                    pass
        PS5ReverseBridge._tune_stream_socket(sock)

    @staticmethod
    def _shutdown_and_close(sock: Optional[socket.socket]) -> None:
        if sock is None:
            return
        try:
            sock.shutdown(socket.SHUT_RDWR)
        except Exception:
            pass
        try:
            sock.close()
        except Exception:
            pass

    @staticmethod
    def _classify_disconnect_reason(exc: Exception) -> str:
        if isinstance(exc, (TimeoutError, socket.timeout)):
            return "timeout"
        msg = str(exc or "").lower()
        if "timed out" in msg or "timeout" in msg:
            return "timeout"
        if "eof" in msg or "socket closed" in msg or "broken pipe" in msg or "reset by peer" in msg:
            return "EOF"
        if "ping failed" in msg:
            return "PING fail"
        return type(exc).__name__

    def _session_duration_s(self) -> float:
        return max(0.0, time.time() - self._connected_at) if self._connected_at > 0 else 0.0

    def _close_active_socket(self, expected_gen: Optional[int] = None):
        with self._lock:
            if expected_gen is not None and expected_gen != self._sock_gen:
                return
            self.connected = False
            old_sock = self._sock
            self._sock = None
        self._shutdown_and_close(old_sock)

    def _handle_new_connection(self, conn: socket.socket, addr, hello: dict) -> bool:
        """
        Validate incoming HELLO BEFORE touching the active connection.
        Rejects stale connections carrying an older `hub_build` when connected,
        and cleanly shuts down superseded sockets while bumping `_sock_gen`.
        Returns True if accepted as the active connection, False if rejected.
        """
        new_title = hello.get("title_id", "UNKNOWN")
        new_build = int(hello.get("build") or 0)
        new_pid = int(hello.get("hub_pid") or 0)
        new_ver = str(hello.get("version") or "")
        is_idle = (not new_title) or (new_title == "IDLE")
        old_sock = None
        title_changed = False

        with self._lock:
            if (
                self.connected
                and self._sock is not None
                and new_build > 0
                and self.hub_build > 0
                and new_build < self.hub_build
            ):
                print(
                    f"[BRIDGE] WARNING: Rejected stale hub connection "
                    f"build=#{new_build} pid={new_pid} (keeping active build=#{self.hub_build} pid={self.hub_pid})",
                    flush=True,
                )
                reject = True
            else:
                reject = False
                if self._sock is not None:
                    print(
                        f"[BRIDGE] WARNING: Replacing active socket "
                        f"build=#{self.hub_build} pid={self.hub_pid} -> build=#{new_build} pid={new_pid}",
                        flush=True,
                    )
                    old_sock = self._sock
                if self.title_id and self.title_id != new_title:
                    title_changed = True
                self._sock = conn
                self._sock_gen += 1
                self.connected = True
                self.title_id = new_title
                self.ps5_ip = hello.get("ip", addr[0])
                self.hub_version = new_ver
                self.hub_build = new_build
                self.hub_pid = new_pid
                self.last_seen = time.time()
                self._connected_at = self.last_seen
                if is_idle:
                    self.tree = {}
                    self.dirs = {"/": []}

        if reject:
            self._shutdown_and_close(conn)
            return False

        if old_sock is not None:
            self._shutdown_and_close(old_sock)
        if title_changed or is_idle:
            self.cleanup_mounts()
        return True

    def _heartbeat_loop(self):
        while True:
            time.sleep(7)
            if not self.connected or self._streaming_active:
                continue
            with self._lock:
                gen = self._sock_gen
                b_num = self.hub_build
                p_num = self.hub_pid
                dur_s = self._session_duration_s()
            try:
                resp, _ = self._rpc({"cmd": "PING"})
                if not resp.get("ok"):
                    raise ConnectionError("PS5 PING failed")
                with self._lock:
                    if gen == self._sock_gen:
                        if "version" in resp:
                            self.hub_version = str(resp.get("version") or "")
                        if "build" in resp:
                            self.hub_build = int(resp.get("build") or 0)
                        if "hub_pid" in resp:
                            self.hub_pid = int(resp.get("hub_pid") or 0)
            except Exception as exc:
                reason = self._classify_disconnect_reason(exc)
                print(
                    f"[BRIDGE] DISCONNECT src=heartbeat reason={reason} "
                    f"build=#{b_num} pid={p_num} dur={dur_s:.1f}s err={exc}",
                    flush=True,
                )
                self._close_active_socket(expected_gen=gen)

    def _accept_loop(self):
        srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind((self.host, self.port))
        srv.listen(4)
        while True:
            conn = None
            assigned = False
            b_num = self.hub_build
            p_num = self.hub_pid
            conn_t0 = time.time()
            try:
                conn, addr = srv.accept()
                self._enable_keepalive(conn)
                conn.settimeout(10.0)
                # Always read HELLO first BEFORE touching the active connection!
                line = self._read_line(conn)
                hello = json.loads(line)
                b_num = int(hello.get("build") or 0)
                p_num = int(hello.get("hub_pid") or 0)
                conn.settimeout(60.0)
                new_title = hello.get("title_id", "UNKNOWN")
                is_idle = (not new_title) or (new_title == "IDLE")
                accepted = self._handle_new_connection(conn, addr, hello)
                if not accepted:
                    continue
                assigned = True
                if not is_idle:
                    self.refresh_tree()
                    try:
                        self.refresh_pkg_stat()
                    except Exception:
                        pass
                    self.ensure_mounted()
                    self.ensure_pkg_mounted()
                else:
                    self._maybe_auto_update_on_idle(int(hello.get("build") or 0))
            except Exception as exc:
                reason = self._classify_disconnect_reason(exc)
                dur_s = max(0.0, time.time() - conn_t0)
                print(
                    f"[BRIDGE] DISCONNECT src=accept assigned={assigned} reason={reason} "
                    f"build=#{b_num} pid={p_num} dur={dur_s:.1f}s err={exc}",
                    flush=True,
                )
                if conn is not None and not assigned:
                    self._shutdown_and_close(conn)
                time.sleep(0.5)

    @staticmethod
    def _read_local_elf_build(elf_path: str) -> int:
        try:
            with open(elf_path, "rb") as f:
                data = f.read()
            if len(data) < 64 * 1024 or not data.startswith(b"\x7fELF"):
                return 0
            needle = b"ARABI_HUB_BUILD_TAG:"
            idx = data.find(needle)
            if idx < 0:
                return 0
            j = idx + len(needle)
            digits = bytearray()
            while j < len(data) and 48 <= data[j] <= 57 and len(digits) < 8:
                digits.append(data[j])
                j += 1
            return int(digits.decode("ascii")) if digits else 0
        except Exception:
            return 0

    def _maybe_auto_update_on_idle(self, connected_build: int) -> None:
        if connected_build <= 0:
            return
        elf_path = os.path.join(
            os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "ps5_hub", "arabi_hub.elf"
        )
        local_build = self._read_local_elf_build(elf_path)
        if local_build <= connected_build:
            return
        auto_enabled = os.environ.get("ARABI_AUTO_UPDATE_HUB", "0").strip() == "1"
        if not auto_enabled:
            if self._auto_update_notified_build != connected_build:
                self._auto_update_notified_build = connected_build
                print(
                    f"[BRIDGE] NOTE: PS5 connected in IDLE on build=#{connected_build}; "
                    f"newer local arabi_hub.elf build=#{local_build} is available (set ARABI_AUTO_UPDATE_HUB=1 to auto-update once per session).",
                    flush=True,
                )
            return
        if self._auto_update_attempted:
            return
        self._auto_update_attempted = True
        print(
            f"[BRIDGE] AUTO-UPDATE: PS5 is IDLE on build=#{connected_build} < local build=#{local_build}; sending SELF_UPDATE once.",
            flush=True,
        )
        try:
            res = self.self_update_hub(elf_path)
            print(f"[BRIDGE] AUTO-UPDATE sent OK: {res}", flush=True)
        except Exception as exc:
            print(f"[BRIDGE] AUTO-UPDATE failed: {exc}", flush=True)

    @staticmethod
    def _read_line(sock: socket.socket) -> str:
        data = bytearray()
        while True:
            b = sock.recv(1)
            if not b:
                raise ConnectionError("EOF waiting for line")
            if b == b"\n":
                return data.decode("utf-8", errors="replace").strip()
            data.extend(b)

    def _rpc(self, cmd: dict, payload: bytes = b"", timeout: float = 0.0) -> Tuple[dict, bytes]:
        with self._lock:
            if not self._sock or not self.connected:
                raise ConnectionError("PS5 غير متصل بالجسر حالياً")
            sock = self._sock
            gen = self._sock_gen
            old_to = None
            try:
                if timeout and timeout > 0:
                    old_to = sock.gettimeout()
                    sock.settimeout(timeout)
                header = (json.dumps(cmd, ensure_ascii=False) + "\n").encode("utf-8")
                sock.sendall(header)
                if payload:
                    sock.sendall(payload)
                resp_line = self._read_line(sock)
                resp = json.loads(resp_line)
                bin_len = int(resp.get("bin_len", 0))
                bin_data = recv_exact(sock, bin_len) if bin_len > 0 else b""
                if gen == self._sock_gen:
                    self.last_seen = time.time()
                return resp, bin_data
            except Exception as e:
                cmd_name = str(cmd.get("cmd") or "")
                reason = self._classify_disconnect_reason(e)
                dur_s = self._session_duration_s()
                print(
                    f"[BRIDGE] DISCONNECT src=rpc cmd={cmd_name} reason={reason} "
                    f"build=#{self.hub_build} pid={self.hub_pid} dur={dur_s:.1f}s err={e}",
                    flush=True,
                )
                if gen == self._sock_gen:
                    self.connected = False
                    self._sock = None
                self._shutdown_and_close(sock)
                raise ConnectionError(f"انقطع الاتصال مع السوني: {e}")
            finally:
                if old_to is not None and gen == self._sock_gen and self._sock is sock:
                    try:
                        sock.settimeout(old_to)
                    except Exception:
                        pass

    def refresh_tree(self) -> int:
        resp, raw = self._rpc({"cmd": "TREE"})
        entries = json.loads(raw.decode("utf-8", errors="replace")) if raw else resp.get("entries", [])
        tree: Dict[str, int] = {"/": -1}
        dirs: Dict[str, set] = {"/": set()}
        for item in entries:
            p = "/" + item["p"].lstrip("/")
            sz = int(item.get("s", 0))
            is_dir = bool(item.get("d", False))
            tree[p] = -1 if is_dir else sz
            parts = [x for x in p.split("/") if x]
            cur = ""
            for i, part in enumerate(parts):
                parent = cur if cur else "/"
                cur = cur + "/" + part
                dirs.setdefault(parent, set()).add(part)
                if i < len(parts) - 1 or is_dir:
                    tree.setdefault(cur, -1)
                    dirs.setdefault(cur, set())
        self.tree = tree
        self.dirs = {k: sorted(v) for k, v in dirs.items()}
        os.makedirs(self._cache_dir(), exist_ok=True)
        with open(os.path.join(self._cache_dir(), "_tree.json"), "w", encoding="utf-8") as f:
            json.dump({"title_id": self.title_id, "tree": self.tree, "dirs": self.dirs}, f, ensure_ascii=False)
        return len(entries)

    def _cache_dir(self) -> str:
        tid = self.title_id or "DEFAULT"
        return os.path.join(CACHE_ROOT, tid)

    def _block_path(self, rel_path: str, block_idx: int) -> str:
        h = hashlib.md5(rel_path.encode("utf-8")).hexdigest()
        d = os.path.join(self._cache_dir(), "blocks", h[:2], h)
        os.makedirs(d, exist_ok=True)
        return os.path.join(d, f"{block_idx}.blk")

    def read_range(self, path: str, offset: int, length: int) -> bytes:
        file_size = self.tree.get(path, -1)
        if file_size < 0 or offset >= file_size:
            return b""
        end = min(offset + length, file_size)
        out = bytearray()
        cur = offset
        while cur < end:
            blk_idx = cur // BLOCK_SIZE
            blk_start = blk_idx * BLOCK_SIZE
            blk_len = min(BLOCK_SIZE, file_size - blk_start)
            blk_file = self._block_path(path, blk_idx)
            if os.path.exists(blk_file):
                with open(blk_file, "rb") as f:
                    blk_data = f.read()
            else:
                _, blk_data = self._rpc({
                    "cmd": "RANGE",
                    "path": path.lstrip("/"),
                    "offset": blk_start,
                    "length": blk_len,
                })
                self.bytes_pulled += len(blk_data)
                tmp = blk_file + ".tmp"
                with open(tmp, "wb") as f:
                    f.write(blk_data)
                os.replace(tmp, blk_file)
            slice_start = cur - blk_start
            slice_end = min(len(blk_data), end - blk_start)
            out.extend(blk_data[slice_start:slice_end])
            cur += (slice_end - slice_start)
            if slice_end <= slice_start:
                break
        return bytes(out)

    def _get_remote_tmp_size(self, title_id: str, rel_dest: str, target: str) -> int:
        if not title_id or not rel_dest:
            return 0
        tmp_rel = rel_dest.lstrip("/") + ".tmp"
        try:
            items = self.list_backport(title_id, target)
            for it in items:
                if not it.get("is_dir") and str(it.get("path") or "").lstrip("/") == tmp_rel:
                    return max(0, int(it.get("size") or 0))
        except Exception:
            pass
        return 0

    def push_backport(
        self,
        title_id: str,
        local_file: str,
        rel_dest: str,
        target: str = "backport",
        tx_id: str = "",
        resume: bool = True,
    ) -> dict:
        if not os.path.isfile(local_file):
            raise FileNotFoundError(f"الملف غير موجود: {local_file}")
        tgt = (target or "backport").strip() or "backport"
        total = os.path.getsize(local_file)
        can_1mb = int(getattr(self, "hub_build", 0) or 0) >= 122
        chunk_size = 256 * 1024
        max_chunk = (1024 * 1024) if can_1mb else (512 * 1024)
        sent = 0
        if resume and not tx_id and total > 256 * 1024:
            existing = self._get_remote_tmp_size(title_id, rel_dest, tgt)
            if 0 < existing < total:
                sent = existing
        t0 = time.time()
        start_sent = sent
        remote_sha256 = ""
        self.transfer_state = {
            "active": True,
            "mode": "push",
            "active_file": rel_dest.lstrip("/"),
            "bytes_done": sent,
            "bytes_total": total,
            "speed_mbps": 0.0,
        }
        try:
            with open(local_file, "rb") as f:
                if sent > 0:
                    f.seek(sent)
                while True:
                    data = f.read(chunk_size)
                    if not data and sent > 0:
                        break
                    if not data and total > 0:
                        break
                    is_last = (sent + len(data) >= total)
                    rpc_req = {
                        "cmd": "PUSH",
                        "title_id": title_id,
                        "path": rel_dest.lstrip("/"),
                        "target": tgt,
                        "offset": sent,
                        "bin_len": len(data),
                        "final": 1 if is_last else 0,
                    }
                    if tx_id:
                        rpc_req["tx_id"] = tx_id
                    ct0 = time.time()
                    resp, _ = self._rpc(rpc_req, payload=data, timeout=45.0)
                    cdt = max(0.01, time.time() - ct0)
                    if not resp.get("ok"):
                        raise RuntimeError(resp.get("error", "فشل دفع الملف إلى السوني"))
                    sent += len(data)
                    self.bytes_pushed += len(data)
                    inst_spd = (len(data) / (1024 * 1024)) / cdt if data else 0.0
                    # Adaptive chunk scaling: 256 KB -> 512 KB -> 1 MB based on measured link speed
                    if inst_spd >= 0.50 and max_chunk >= 1024 * 1024:
                        chunk_size = 1024 * 1024
                    elif inst_spd >= 0.25:
                        chunk_size = 512 * 1024
                    else:
                        chunk_size = 256 * 1024
                    elapsed = max(0.01, time.time() - t0)
                    speed = round(((sent - start_sent) / (1024 * 1024)) / elapsed, 2)
                    self.transfer_state.update({
                        "bytes_done": sent,
                        "speed_mbps": speed,
                    })
                    if is_last and "written_size" in resp:
                        wsz = int(resp["written_size"])
                        if wsz != total:
                            raise RuntimeError(f"عدم تطابق حجم الملف على السوني: متوقع {total} بايت والمكتوب {wsz} بايت")
                    if is_last and resp.get("sha256"):
                        remote_sha256 = str(resp["sha256"])
                    if is_last:
                        break
            elapsed = max(0.01, time.time() - t0)
            speed_mbps = round(((sent - start_sent) / (1024 * 1024)) / elapsed, 2)
            out = {
                "ok": True,
                "title_id": title_id,
                "path": rel_dest,
                "target": tgt,
                "bytes": sent,
                "resumed_from": start_sent,
                "transport": "bore_push",
                "speed_mbps": speed_mbps,
            }
            if remote_sha256:
                out["sha256"] = remote_sha256
            if tx_id:
                out["tx_id"] = tx_id
            return out
        finally:
            self.transfer_state["active"] = False

    @staticmethod
    def _resolve_url_ipv4(url: str) -> Tuple[str, str, int, str]:
        """Parse URL and resolve hostname strictly to IPv4 (AF_INET) on the studio server."""
        from urllib.parse import urlparse
        u = urlparse(url)
        host = (u.hostname or "").strip()
        port = int(u.port or (443 if u.scheme == "https" else 80))
        http_path = u.path or "/"
        if u.query:
            http_path = f"{http_path}?{u.query}"
        if not host:
            raise ValueError(f"رابط غير صالح: {url}")
        infos = socket.getaddrinfo(host, port, socket.AF_INET, socket.SOCK_STREAM)
        if not infos:
            raise RuntimeError(f"تعذّر حل IPv4 للنطاق: {host}")
        resolved_ip = str(infos[0][4][0])
        return resolved_ip, host, port, http_path

    def http_pull_file(
        self,
        title_id: str,
        local_file: str,
        rel_dest: str,
        url: str,
        token: str,
        target: str = "backport",
        expected_sha256: str = "",
        chunk_bytes: int = 16 * 1024 * 1024,
    ) -> dict:
        """Fast Cloudflare HTTPS direct push: PS5 pulls 16 MB Range chunks over raw IPv4 + BearSSL SNI."""
        if not os.path.isfile(local_file):
            raise FileNotFoundError(f"الملف غير موجود: {local_file}")
        resolved_ip, sni_host, port, http_path = self._resolve_url_ipv4(url)
        tgt = (target or "backport").strip() or "backport"
        total = os.path.getsize(local_file)
        if not expected_sha256:
            import hashlib
            h = hashlib.sha256()
            with open(local_file, "rb") as f:
                while blk := f.read(4 * 1024 * 1024):
                    h.update(blk)
            expected_sha256 = h.hexdigest()

        off = 0
        existing = self._get_remote_tmp_size(title_id, rel_dest, tgt)
        if 0 < existing < total:
            off = existing
        start_off = off
        t0 = time.time()
        remote_sha256 = ""
        self.transfer_state = {
            "active": True,
            "mode": "push",
            "active_file": rel_dest.lstrip("/"),
            "bytes_done": off,
            "bytes_total": total,
            "speed_mbps": 0.0,
        }
        try:
            while off < total or (total == 0 and off == 0):
                req_len = min(chunk_bytes, max(0, total - off))
                is_final = (off + req_len >= total)
                resp, _ = self._rpc({
                    "cmd": "HTTP_PULL",
                    "title_id": title_id,
                    "path": rel_dest.lstrip("/"),
                    "target": tgt,
                    "url": url,
                    "resolved_ip": resolved_ip,
                    "host": sni_host,
                    "port": port,
                    "http_path": http_path,
                    "token": token,
                    "offset": off,
                    "length": req_len,
                    "expected_size": total,
                    "expected_sha256": expected_sha256 if is_final else "",
                    "final": 1 if is_final else 0,
                }, timeout=120.0)
                if not resp.get("ok"):
                    raw_s = json.dumps(resp, ensure_ascii=False)
                    print(f"[HTTP_PULL] PS5 error resp: {raw_s}", flush=True)
                    raise RuntimeError(f"{resp.get('error', 'فشل HTTP_PULL على السوني')} | raw={raw_s}")
                got = int(resp.get("received", req_len))
                if got <= 0 and total > off:
                    raise RuntimeError("HTTP_PULL أعاد 0 بايت قبل اكتمال الملف")
                off += got
                self.bytes_pushed += got
                elapsed = max(0.01, time.time() - t0)
                spd = round(((off - start_off) / (1024 * 1024)) / elapsed, 2)
                self.transfer_state.update({"bytes_done": off, "speed_mbps": spd})
                if is_final:
                    remote_sha256 = str(resp.get("sha256") or "")
                    wsz = int(resp.get("written_size", off))
                    if wsz != total:
                        raise RuntimeError(f"عدم تطابق الحجم بعد HTTP_PULL: {wsz} != {total}")
                    break
            elapsed = max(0.01, time.time() - t0)
            spd = round(((off - start_off) / (1024 * 1024)) / elapsed, 2)
            return {
                "ok": True,
                "title_id": title_id,
                "path": rel_dest,
                "target": tgt,
                "bytes": off,
                "resumed_from": start_off,
                "resolved_ip": resolved_ip,
                "sha256": remote_sha256 or expected_sha256,
                "transport": "bearssl_pull",
                "speed_mbps": spd,
            }
        finally:
            self.transfer_state["active"] = False

    def http_put_file(
        self,
        rel_path: str,
        local_out_path: str,
        url: str,
        token: str,
        progress_cb=None,
        chunk_bytes: int = 512 * 1024,
        resume: bool = True,
    ) -> dict:
        """Fast Cloudflare HTTPS direct pull: PS5 streams adaptive 512KB->2MB->4MB chunks over raw IPv4 + BearSSL SNI."""
        resolved_ip, sni_host, port, http_path = self._resolve_url_ipv4(url)
        clean_rel = rel_path.lstrip("/")
        out_path = os.path.abspath(local_out_path)
        os.makedirs(os.path.dirname(out_path) or ".", exist_ok=True)
        tmp_p = out_path + ".tmp"
        off = 0
        if resume and os.path.isfile(tmp_p):
            try:
                off = os.path.getsize(tmp_p)
            except OSError:
                off = 0
        start_off = off
        total = None
        min_chunk = 512 * 1024
        max_chunk = 4 * 1024 * 1024
        target_chunk_s = 13.5
        backoff_s = 25.0
        cur_chunk = max(min_chunk, min(int(chunk_bytes or min_chunk), max_chunk))
        t0 = time.time()
        self.transfer_state = {
            "active": True,
            "mode": "pull",
            "active_file": clean_rel,
            "bytes_done": off,
            "bytes_total": 0,
            "speed_mbps": 0.0,
        }
        try:
            while True:
                is_final_guess = False if total is None else (off + cur_chunk >= total)
                ct0 = time.time()
                resp, _ = self._rpc({
                    "cmd": "HTTP_PUT",
                    "target": "app0",
                    "path": clean_rel,
                    "url": url,
                    "resolved_ip": resolved_ip,
                    "host": sni_host,
                    "port": port,
                    "http_path": http_path,
                    "token": token,
                    "offset": off,
                    "length": cur_chunk,
                    "final": 1 if is_final_guess else 0,
                }, timeout=45.0)
                cdt = max(0.01, time.time() - ct0)
                if not resp.get("ok"):
                    raw_s = json.dumps(resp, ensure_ascii=False)
                    print(f"[HTTP_PUT] PS5 error resp: {raw_s}", flush=True)
                    raise RuntimeError(f"{resp.get('error', 'فشل HTTP_PUT من السوني')} | raw={raw_s}")
                total = int(resp.get("size", 0))
                sent = int(resp.get("sent", 0))
                off += sent
                self.bytes_pulled += sent
                chunk_spd = (sent / (1024 * 1024)) / cdt if sent > 0 else 0.0
                elapsed = max(0.01, time.time() - t0)
                spd = round(((off - start_off) / (1024 * 1024)) / elapsed, 2)
                self.transfer_state.update({"bytes_done": off, "bytes_total": total, "speed_mbps": spd})
                if progress_cb and total > 0:
                    progress_cb(off, total)
                if off >= total:
                    # If first chunk already covered entire file (total <= cur_chunk), finalize atomically.
                    if not is_final_guess and os.path.isfile(tmp_p):
                        os.replace(tmp_p, out_path)
                    break
                if sent <= 0:
                    raise RuntimeError("HTTP_PUT توقّف عند 0 بايت")
                # Dynamic adaptive sizing: target ~12-15s per chunk (512 KB..4 MB), halve on >25s
                prev_chunk = cur_chunk
                if cdt > backoff_s:
                    cur_chunk = max(min_chunk, cur_chunk // 2)
                elif sent >= int(cur_chunk * 0.9):
                    # Estimate safe bytes for target_chunk_s from measured round-trip throughput
                    raw_target = int((sent / cdt) * target_chunk_s)
                    # Align to 256 KB step and clamp to [min_chunk, max_chunk]
                    aligned = (raw_target // (256 * 1024)) * (256 * 1024)
                    if cdt > 18.0:
                        # Above 18s do not grow further; stay conservative well below 40s PS5 deadline
                        aligned = min(aligned, cur_chunk)
                    cur_chunk = max(min_chunk, min(max_chunk, aligned))
                if cur_chunk != prev_chunk:
                    print(
                        f"[HTTP_PUT] ADAPT file={os.path.basename(clean_rel)} "
                        f"chunk {prev_chunk // 1024}KB -> {cur_chunk // 1024}KB "
                        f"(cdt={cdt:.2f}s spd={chunk_spd:.2f}MB/s)",
                        flush=True,
                    )
            return {
                "ok": True,
                "path": clean_rel,
                "local_path": out_path,
                "bytes": off,
                "resumed_from": start_off,
                "pulled": off - start_off,
                "transport": "bearssl_put",
            }
        finally:
            self.transfer_state["active"] = False

    def commit_tx(self, title_id: str, tx_id: str, target: str = "backport") -> dict:
        tid = (title_id or self.title_id or "").strip()
        if not tid or not tx_id:
            raise ValueError("يرجى تحديد رمز اللعبة وtx_id")
        tgt = (target or "backport").strip() or "backport"
        resp, _ = self._rpc({"cmd": "COMMIT_TX", "title_id": tid, "target": tgt, "tx_id": tx_id})
        if not resp.get("ok"):
            raise RuntimeError(resp.get("error", "فشل تنفيذ COMMIT_TX على السوني"))
        return resp

    def rollback_tx(self, title_id: str, tx_id: str, target: str = "backport") -> dict:
        tid = (title_id or self.title_id or "").strip()
        if not tid or not tx_id:
            raise ValueError("يرجى تحديد رمز اللعبة وtx_id")
        tgt = (target or "backport").strip() or "backport"
        resp, _ = self._rpc({"cmd": "ROLLBACK_TX", "title_id": tid, "target": tgt, "tx_id": tx_id})
        if not resp.get("ok"):
            raise RuntimeError(resp.get("error", "فشل تنفيذ ROLLBACK_TX على السوني"))
        return resp

    def list_backport(self, title_id: str = "", target: str = "backport") -> List[dict]:
        tid = (title_id or self.title_id or "").strip()
        if not tid:
            raise ValueError("يرجى تحديد رمز اللعبة (title_id)")
        tgt = (target or "backport").strip() or "backport"
        try:
            resp, raw = self._rpc({"cmd": "LIST_BACKPORT", "title_id": tid, "target": tgt})
        except ConnectionError:
            raise ConnectionError("نسخة arabi_hub.elf على السوني قديمة أو انقطع الاتصال — حدّث arabi_hub.elf لدعم إدارة الباكبورت.")
        if not resp.get("ok"):
            err = resp.get("error", "فشل سرد ملفات الباكبورت")
            if "unknown" in err.lower():
                raise RuntimeError("نسخة arabi_hub.elf على السوني قديمة ولا تدعم LIST_BACKPORT — يرجى تحديث arabi_hub.elf.")
            raise RuntimeError(err)
        entries = json.loads(raw.decode("utf-8", errors="replace")) if raw else []
        return [
            {"path": item.get("p", ""), "is_dir": bool(item.get("d", False)), "size": int(item.get("s", 0))}
            for item in entries
        ]

    def delete_backport(self, title_id: str, rel_path: str = "", target: str = "backport") -> dict:
        tid = (title_id or self.title_id or "").strip()
        if not tid:
            raise ValueError("يرجى تحديد رمز اللعبة (title_id)")
        tgt = (target or "backport").strip() or "backport"
        try:
            resp, _ = self._rpc({"cmd": "DELETE_BACKPORT", "title_id": tid, "rel_path": rel_path.lstrip("/"), "target": tgt})
        except ConnectionError:
            raise ConnectionError("نسخة arabi_hub.elf على السوني قديمة أو انقطع الاتصال — حدّث arabi_hub.elf لدعم حذف الباكبورت.")
        if not resp.get("ok"):
            err = resp.get("error", "فشل حذف الباكبورت")
            if "unknown" in err.lower():
                raise RuntimeError("نسخة arabi_hub.elf على السوني قديمة ولا تدعم DELETE_BACKPORT — يرجى تحديث arabi_hub.elf.")
            raise RuntimeError(err)
        return {"ok": True, "title_id": tid, "rel_path": rel_path, "target": tgt}

    def _pull_file_once(self, clean_rel: str, out_path: str, progress_cb=None) -> dict:
        offset = os.path.getsize(out_path) if os.path.isfile(out_path) else 0
        self._streaming_active = True
        try:
            with self._lock:
                if not self._sock or not self.connected:
                    raise ConnectionError("PS5 غير متصل بالجسر حالياً")
                try:
                    header = (json.dumps({
                        "cmd": "STREAM_PULL",
                        "path": clean_rel,
                        "offset": offset,
                    }, ensure_ascii=False) + "\n").encode("utf-8")
                    self._sock.sendall(header)
                    resp_line = self._read_line(self._sock)
                    resp = json.loads(resp_line)
                except Exception as e:
                    self.connected = False
                    try:
                        self._sock.close()
                    except Exception:
                        pass
                    self._sock = None
                    raise ConnectionError(f"انقطع الاتصال مع السوني: {e}")

                if not resp.get("ok"):
                    self.last_seen = time.time()
                    raise RuntimeError(resp.get("error", "فشل سحب الملف من السوني"))

                remaining = int(resp.get("size", 0))
                total_size = offset + remaining
                self.last_seen = time.time()

                if remaining <= 0:
                    if progress_cb and total_size > 0:
                        progress_cb(total_size, total_size)
                    return {
                        "ok": True,
                        "path": clean_rel,
                        "local_path": out_path,
                        "bytes": total_size,
                        "resumed_from": offset,
                        "pulled": 0,
                    }

                pulled = 0
                last_cb = 0.0
                t0 = time.time()
                self.transfer_state = {
                    "active": True,
                    "mode": "pull",
                    "active_file": clean_rel,
                    "bytes_done": offset,
                    "bytes_total": total_size,
                    "speed_mbps": 0.0,
                }
                mode = "ab" if offset > 0 else "wb"
                try:
                    with open(out_path, mode) as f:
                        while pulled < remaining:
                            to_recv = min(512 * 1024, remaining - pulled)
                            chunk = self._sock.recv(to_recv)
                            if not chunk:
                                raise ConnectionError("EOF أثناء تدفق الملف")
                            f.write(chunk)
                            pulled += len(chunk)
                            self.bytes_pulled += len(chunk)
                            self.last_seen = time.time()
                            now = time.time()
                            elapsed = max(0.01, now - t0)
                            self.transfer_state["bytes_done"] = offset + pulled
                            self.transfer_state["speed_mbps"] = round((pulled / (1024 * 1024)) / elapsed, 2)
                            if progress_cb and (now - last_cb >= 0.35 or pulled >= remaining):
                                last_cb = now
                                progress_cb(offset + pulled, total_size)
                        f.flush()
                except Exception as e:
                    self.connected = False
                    try:
                        self._sock.close()
                    except Exception:
                        pass
                    self._sock = None
                    raise ConnectionError(f"انقطع الاتصال مع السوني أثناء السحب: {e}")

                return {
                    "ok": True,
                    "path": clean_rel,
                    "local_path": out_path,
                    "bytes": offset + pulled,
                    "resumed_from": offset,
                    "pulled": pulled,
                }
        finally:
            self._streaming_active = False
            self.transfer_state["active"] = False

    def ps5_pull_file(self, rel_path: str, local_out_path: str, progress_cb=None) -> dict:
        clean_rel = rel_path.lstrip("/")
        out_path = os.path.abspath(local_out_path)
        os.makedirs(os.path.dirname(out_path) or ".", exist_ok=True)
        max_attempts = 5
        last_err: Optional[Exception] = None
        for attempt in range(1, max_attempts + 1):
            if not self.connected and attempt > 1:
                for _ in range(10):
                    if self.connected:
                        break
                    time.sleep(0.5)
            try:
                return self._pull_file_once(clean_rel, out_path, progress_cb=progress_cb)
            except (ConnectionError, TimeoutError, OSError) as e:
                last_err = e
                if attempt < max_attempts:
                    time.sleep(3)
                    continue
                raise
        raise ConnectionError(str(last_err) if last_err else "فشل سحب الملف من السوني")

    pull_file = ps5_pull_file

    def refresh_pkg_stat(self, title_id: str = "") -> dict:
        cmd = {"cmd": "PKG_STAT"}
        if title_id:
            cmd["title_id"] = title_id
        resp, _ = self._rpc(cmd)
        new_files: Dict[str, int] = {}
        if resp.get("app_exists"):
            new_files["/app.pkg"] = int(resp.get("app_size", 0))
        if resp.get("patch_exists"):
            new_files["/patch.pkg"] = int(resp.get("patch_size", 0))
        with self._pkg_cache_lock:
            self.pkg_stat = resp
            self.pkg_files = new_files
            self._pkg_cache.clear()
        return resp

    def read_pkg_range(self, target: str, offset: int, length: int) -> bytes:
        key = "/patch.pkg" if target == "patch" else "/app.pkg"
        file_size = self.pkg_files.get(key, -1)
        if file_size < 0 or offset < 0 or offset >= file_size or length <= 0:
            return b""
        end = min(offset + length, file_size)
        out = bytearray()
        cur = offset
        while cur < end:
            blk_idx = cur // BLOCK_SIZE
            blk_start = blk_idx * BLOCK_SIZE
            blk_len = min(BLOCK_SIZE, file_size - blk_start)
            cache_key = (target, blk_idx)
            with self._pkg_cache_lock:
                blk_data = self._pkg_cache.get(cache_key)
                if blk_data is not None:
                    self._pkg_cache.move_to_end(cache_key)
            if blk_data is None:
                resp, blk_data = self._rpc({
                    "cmd": "PKG_RANGE",
                    "target": target,
                    "title_id": self.title_id,
                    "offset": blk_start,
                    "length": blk_len,
                })
                if not resp.get("ok"):
                    raise OSError("PKG_RANGE failed on PS5")
                if blk_len > 0 and not blk_data:
                    break
                with self._pkg_cache_lock:
                    self.pkg_bytes_pulled += len(blk_data)
                    self._pkg_cache[cache_key] = blk_data
                    self._pkg_cache.move_to_end(cache_key)
                    while len(self._pkg_cache) > MAX_PKG_MEM_BLOCKS:
                        self._pkg_cache.popitem(last=False)
            slice_start = cur - blk_start
            slice_end = min(len(blk_data), end - blk_start)
            out.extend(blk_data[slice_start:slice_end])
            cur += (slice_end - slice_start)
            if slice_end <= slice_start:
                break
        return bytes(out)

    def push_pkg(self, local_file: str, remote_filename: str = "") -> dict:
        if not os.path.isfile(local_file):
            raise FileNotFoundError(f"الملف غير موجود: {local_file}")
        fname = (remote_filename or os.path.basename(local_file)).strip()
        if not fname or ".." in fname or "/" in fname or "\\" in fname:
            raise ValueError(f"اسم ملف غير صالح: {fname}")
        if not fname.lower().endswith(".pkg"):
            fname += ".pkg"

        total = os.path.getsize(local_file)
        chunk_size = (1024 * 1024) if int(getattr(self, "hub_build", 0) or 0) >= 122 else (512 * 1024)
        sent = 0
        remote_path = f"/data/pkg/{fname}"
        with open(local_file, "rb") as f:
            while True:
                data = f.read(chunk_size)
                if not data:
                    if total == 0 and sent == 0:
                        resp, _ = self._rpc({
                            "cmd": "PUSH_PKG",
                            "filename": fname,
                            "offset": 0,
                            "bin_len": 0,
                            "final": 1,
                        })
                        if not resp.get("ok"):
                            raise RuntimeError(resp.get("error", "فشل دفع ملف PKG إلى السوني"))
                        remote_path = resp.get("path", remote_path)
                    break
                is_last = (sent + len(data) >= total)
                resp, _ = self._rpc({
                    "cmd": "PUSH_PKG",
                    "filename": fname,
                    "offset": sent,
                    "bin_len": len(data),
                    "final": 1 if is_last else 0,
                }, payload=data)
                if not resp.get("ok"):
                    raise RuntimeError(resp.get("error", "فشل دفع ملف PKG إلى السوني"))
                remote_path = resp.get("path", remote_path)
                sent += len(data)
                self.bytes_pushed += len(data)
        return {"ok": True, "filename": fname, "remote_path": remote_path, "bytes": sent}

    def self_update_hub(self, local_elf: str = "") -> dict:
        """Push a new arabi_hub.elf to the PS5 and trigger hot-reload via 127.0.0.1:9021."""
        elf_path = local_elf.strip() if local_elf else os.path.join(
            os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "ps5_hub", "arabi_hub.elf"
        )
        if not os.path.isfile(elf_path):
            raise FileNotFoundError(f"الملف غير موجود: {elf_path}")
        total = os.path.getsize(elf_path)
        if total <= 0:
            raise ValueError(f"ملف ELF فارغ: {elf_path}")
        chunk_size = (1024 * 1024) if int(getattr(self, "hub_build", 0) or 0) >= 122 else (512 * 1024)
        sent = 0
        reloading = False
        with open(elf_path, "rb") as f:
            while True:
                data = f.read(chunk_size)
                if not data:
                    break
                is_last = (sent + len(data) >= total)
                resp, _ = self._rpc({
                    "cmd": "SELF_UPDATE",
                    "offset": sent,
                    "bin_len": len(data),
                    "final": 1 if is_last else 0,
                }, payload=data)
                if not resp.get("ok"):
                    raise RuntimeError(resp.get("error", "فشل التحديث الذاتي لـ arabi_hub.elf"))
                sent += len(data)
                self.bytes_pushed += len(data)
                if is_last:
                    reloading = bool(resp.get("reloading", False))
        return {"ok": True, "elf_path": elf_path, "bytes": sent, "reloading": reloading}

    def read_overlay_log(self) -> str:
        """Read the tail (last 4 KB) of /data/arabi_overlay/status.log from PS5."""
        resp, raw = self._rpc({"cmd": "READ_OVERLAY_LOG"})
        if not resp.get("ok"):
            raise RuntimeError(resp.get("error", "فشل قراءة status.log"))
        return raw.decode("utf-8", errors="replace") if raw else ""

    def pull_target_file(self, title_id: str, rel_path: str, local_out_path: str, target: str = "kraken") -> dict:
        """Pull a file from /data/krakenmount/caches or /data/homebrew/backports on PS5."""
        tid = (title_id or "").strip()
        tgt = (target or "kraken").strip() or "kraken"
        clean_rel = rel_path.lstrip("/")
        out_abs = os.path.abspath(local_out_path)
        os.makedirs(os.path.dirname(out_abs), exist_ok=True)
        chunk_size = 512 * 1024
        offset = 0
        total_size = None
        with open(out_abs, "wb") as f:
            while True:
                resp, data = self._rpc({
                    "cmd": "RANGE_TARGET",
                    "title_id": tid,
                    "path": clean_rel,
                    "target": tgt,
                    "offset": offset,
                    "length": chunk_size,
                })
                if not resp.get("ok"):
                    raise RuntimeError(resp.get("error", f"فشل سحب {clean_rel}"))
                total_size = int(resp.get("size", 0))
                if data:
                    f.write(data)
                    offset += len(data)
                if offset >= total_size or not data:
                    break
        return {"ok": True, "title_id": tid, "path": clean_rel, "target": tgt, "local_path": out_abs, "bytes": offset}

    def afr_probe(self, title_id: str = "") -> dict:
        """Read-only AFR GOT/PLT probe on the running PS5 game process."""
        resp, raw = self._rpc({"cmd": "AFR_PROBE", "title_id": (title_id or "").strip()})
        if not resp.get("ok"):
            raise RuntimeError(resp.get("error", "فشل AFR_PROBE"))
        if raw:
            return json.loads(raw.decode("utf-8", errors="replace"))
        return resp

    def nullfs_probe(self) -> dict:
        """Opt-in manual diagnostic: getmntinfo() + isolated /data nullfs MNT_RDONLY test."""
        resp, raw = self._rpc({"cmd": "NULLFS_PROBE"}, timeout=30.0)
        if not resp.get("ok"):
            raise RuntimeError(resp.get("error", "فشل NULLFS_PROBE"))
        if raw:
            return json.loads(raw.decode("utf-8", errors="replace"))
        return resp

    def ram_scan_gxt2(self, title_id: str = "") -> dict:
        """Read-only scan of RW process memory for decrypted RAGE GXT2/YLDB tables."""
        self._streaming_active = True
        try:
            resp, raw = self._rpc(
                {"cmd": "RAM_SCAN_GXT2", "title_id": (title_id or "").strip()},
                timeout=120.0,
            )
            if not resp.get("ok"):
                raise RuntimeError(resp.get("error", "فشل RAM_SCAN_GXT2"))
            if raw:
                return json.loads(raw.decode("utf-8", errors="replace"))
            return resp
        finally:
            self._streaming_active = False

    def vision_probe(self, title_id: str = "") -> dict:
        """Read-only VideoOut & SceShellUI probe for ArabiVision Offline."""
        resp, raw = self._rpc({"cmd": "VISION_PROBE", "title_id": (title_id or "").strip()}, timeout=60.0)
        if not resp.get("ok"):
            raise RuntimeError(resp.get("error", "فشل VISION_PROBE"))
        if raw:
            return json.loads(raw.decode("utf-8", errors="replace"))
        return resp

    def vision_show(self, text: str = "", host: str = "", port: int = 9028) -> dict:
        """Send UTF-8 subtitle text through the active arabi_hub.elf tunnel (loopback :9029/:9028 on PS5)."""
        resp, _ = self._rpc({"cmd": "VISION_SHOW", "text": text or ""}, timeout=15.0)
        if not resp.get("ok"):
            raise RuntimeError(resp.get("error", "فشل VISION_SHOW"))
        return {
            "ok": True,
            "text": text,
            "udp_sent": resp.get("udp_sent", -1),
            "tcp_sent": resp.get("tcp_sent", -1),
            "vision_status": resp.get("vision_status"),
        }

    def afr_hook(self, title_id: str = "") -> dict:
        """Install Arabi-AFR Data-Only GOT/PLT hooks on the running PS5 game process."""
        resp, _ = self._rpc({"cmd": "AFR_HOOK", "title_id": (title_id or "").strip()})
        if not resp.get("ok"):
            raise RuntimeError(resp.get("error", "فشل AFR_HOOK"))
        return resp

    def afr_watchdog_clear(self, title_id: str = "") -> dict:
        """Clear AFR auto-quarantine watchdog and attempt lock on the connected PS5."""
        resp, _ = self._rpc({"cmd": "AFR_WATCHDOG_CLEAR", "title_id": (title_id or "").strip()})
        if not resp.get("ok"):
            raise RuntimeError(resp.get("error", "فشل AFR_WATCHDOG_CLEAR"))
        return resp

    def dump_eboot_mem(self, title_id: str = "") -> dict:
        """Gate 1: Stream decrypted eboot.bin PT_LOAD segments from PS5 memory into workspace/<TITLE_ID>_synapse/."""
        with self._lock:
            if not self._sock or not self.connected:
                raise ConnectionError("PS5 غير متصل بالجسر حالياً")
            self._streaming_active = True
            old_to = None
            try:
                old_to = self._sock.gettimeout()
                self._sock.settimeout(60.0)
                req = (json.dumps({"cmd": "DUMP_EBOOT_MEM", "title_id": (title_id or "").strip()}, ensure_ascii=False) + "\n").encode("utf-8")
                self._sock.sendall(req)

                init_line = self._read_line(self._sock)
                init_resp = json.loads(init_line)
                if not init_resp.get("ok"):
                    raise RuntimeError(init_resp.get("error", "فشل DUMP_EBOOT_MEM"))

                bin_len = int(init_resp.get("bin_len", 0))
                hdr_blob = recv_exact(self._sock, bin_len) if bin_len > 0 else b""
                ehdr_sz = 64
                ph_sz = 56
                ehdr_bytes = bytearray(hdr_blob[:ehdr_sz])
                phdrs_bytes = hdr_blob[ehdr_sz:]
                e_phnum = int(init_resp.get("e_phnum", 0))

                parsed_phdrs = []
                new_offsets: Dict[int, int] = {}
                cur_foff = 0x4000
                for i in range(e_phnum):
                    off = i * ph_sz
                    if off + ph_sz <= len(phdrs_bytes):
                        p_type, p_flags, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align = struct.unpack(
                            "<IIQQQQQQ", phdrs_bytes[off:off + ph_sz]
                        )
                        if p_type in (1, 0x61000010) and p_filesz > 0:  # PT_LOAD / PT_SCE_RELRO
                            new_offsets[i] = cur_foff
                            cur_foff += ((p_filesz + 0x3FFF) // 0x4000) * 0x4000
                        else:
                            new_offsets[i] = 0
                        parsed_phdrs.append([p_type, p_flags, new_offsets[i], p_vaddr, p_paddr, p_filesz, p_memsz, p_align])

                tid = str(init_resp.get("title_id") or title_id or "UNKNOWN").strip() or "UNKNOWN"
                repo_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
                out_dir = os.path.join(repo_root, "workspace", f"{tid}_synapse")
                os.makedirs(out_dir, exist_ok=True)
                eboot_path = os.path.join(out_dir, "eboot_dump.elf")
                seg_json_path = os.path.join(out_dir, "segments.json")

                segments = []
                seg_bytes_read: Dict[int, int] = {}
                total_bytes = 0
                with open(eboot_path, "wb") as ef:
                    while True:
                        msg_line = self._read_line(self._sock)
                        msg = json.loads(msg_line)
                        phase = msg.get("phase")
                        if phase == "chunk":
                            clen = int(msg.get("bin_len", 0))
                            chunk = recv_exact(self._sock, clen) if clen > 0 else b""
                            seg_idx = int(msg.get("seg", 0))
                            seg_off = int(msg.get("offset", 0))
                            file_off = new_offsets.get(seg_idx, 0x4000) + seg_off
                            ef.seek(file_off)
                            ef.write(chunk)
                        elif phase == "seg_done":
                            segments.append(msg)
                            seg_bytes_read[int(msg.get("seg", -1))] = int(msg.get("bytes_read", 0))
                        elif phase == "done":
                            total_bytes = int(msg.get("total_bytes", 0))
                            break
                        else:
                            raise RuntimeError(msg.get("error", f"unexpected phase: {phase}"))

                    # Rebuild clean Elf64_Ehdr (e_phoff=64, e_shoff=0, e_shnum=0, e_shstrndx=0) + Elf64_Phdr[]
                    if len(ehdr_bytes) == ehdr_sz:
                        struct.pack_into("<Q", ehdr_bytes, 32, 64)   # e_phoff = 64
                        struct.pack_into("<Q", ehdr_bytes, 40, 0)    # e_shoff = 0
                        struct.pack_into("<HHHH", ehdr_bytes, 54, ph_sz, len(parsed_phdrs), 0, 0)
                        ef.seek(0)
                        ef.write(ehdr_bytes)
                        ef.seek(64)
                        load_ranges = []
                        for i, ph in enumerate(parsed_phdrs):
                            if ph[0] in (1, 0x61000010):  # PT_LOAD / PT_SCE_RELRO
                                ph[5] = seg_bytes_read.get(i, 0)  # p_filesz = actual bytes dumped
                                if ph[5] == 0:
                                    ph[2] = 0
                                else:
                                    load_ranges.append((ph[3], ph[2], ph[5]))  # (p_vaddr, p_offset, p_filesz)
                        for i, ph in enumerate(parsed_phdrs):
                            if ph[0] not in (1, 0x61000010):
                                mapped = False
                                p_vaddr = ph[3]
                                if p_vaddr != 0:
                                    for lvaddr, lfoff, lfsz in load_ranges:
                                        if lvaddr <= p_vaddr < lvaddr + lfsz:
                                            ph[2] = lfoff + (p_vaddr - lvaddr)
                                            max_sz = (lvaddr + lfsz) - p_vaddr
                                            if ph[5] > max_sz:
                                                ph[5] = max_sz
                                            mapped = True
                                            break
                                if not mapped:
                                    ph[2] = 0
                                    ph[5] = 0
                            ef.write(struct.pack("<IIQQQQQQ", *ph))

                seg_report = {
                    "title_id": tid,
                    "pid": init_resp.get("pid"),
                    "mapbase": init_resp.get("mapbase"),
                    "e_type": init_resp.get("e_type"),
                    "e_phnum": e_phnum,
                    "total_bytes": total_bytes,
                    "segments": segments,
                }
                with open(seg_json_path, "w", encoding="utf-8") as sf:
                    json.dump(seg_report, sf, ensure_ascii=False, indent=2)

                readelf_ok = False
                readelf_out = ""
                if shutil.which("readelf"):
                    try:
                        proc = subprocess.run(
                            ["readelf", "-h", "-l", eboot_path],
                            capture_output=True, text=True, timeout=10, check=False
                        )
                        readelf_ok = (proc.returncode == 0)
                        readelf_out = (proc.stdout or proc.stderr or "")[:4096]
                    except Exception as re_err:
                        readelf_out = str(re_err)

                self.last_seen = time.time()
                return {
                    "ok": True,
                    "title_id": tid,
                    "pid": init_resp.get("pid"),
                    "mapbase": init_resp.get("mapbase"),
                    "eboot_dump": eboot_path,
                    "segments_json": seg_json_path,
                    "total_bytes": total_bytes,
                    "segments_count": len(segments),
                    "segments": segments,
                    "readelf_ok": readelf_ok,
                    "readelf_output": readelf_out,
                }
            except RuntimeError:
                raise
            except Exception as e:
                self.connected = False
                try:
                    self._sock.close()
                except Exception:
                    pass
                self._sock = None
                raise ConnectionError(f"انقطع الاتصال أثناء DUMP_EBOOT_MEM: {e}")
            finally:
                self._streaming_active = False
                if old_to is not None and self._sock is not None:
                    try:
                        self._sock.settimeout(old_to)
                    except Exception:
                        pass

    def xray_probe(self, title_id: str = "") -> dict:
        """Layer 0: Read-only X-RAY Auto-Engine Fingerprinter + GOT/library inventory."""
        resp, raw = self._rpc({"cmd": "XRAY_PROBE", "title_id": (title_id or "").strip()}, timeout=60.0)
        if not resp.get("ok"):
            raise RuntimeError(resp.get("error", "فشل XRAY_PROBE"))
        if raw:
            return json.loads(raw.decode("utf-8", errors="replace"))
        return resp

    def synapse_arena_test(self, title_id: str = "") -> dict:
        """Gate 2 Hardened: Split RX/RW Clean-Arena 32MB allocation & verification test."""
        resp, _ = self._rpc({"cmd": "SYNAPSE_ARENA_TEST", "title_id": (title_id or "").strip()}, timeout=30.0)
        if not resp.get("ok") and resp.get("disabled"):
            raise RuntimeError(resp.get("error", "TITLE_ID disabled by 10s Crash Watchdog"))
        return resp

    @staticmethod
    def _cleanup_mount(mount_point: str = MOUNT_POINT):
        for cmd in (["fusermount", "-uz", mount_point], ["fusermount3", "-uz", mount_point], ["umount", "-l", mount_point]):
            if shutil.which(cmd[0]):
                try:
                    subprocess.run(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=5, check=False)
                    if cmd[0].startswith("fusermount"):
                        break
                except Exception:
                    pass

    @staticmethod
    def _ensure_mount_dir(mount_point: str):
        if os.path.isdir(mount_point):
            return
        try:
            os.makedirs(mount_point, exist_ok=True)
        except PermissionError:
            if shutil.which("sudo"):
                subprocess.run(["sudo", "mkdir", "-p", mount_point], check=True)
                subprocess.run(["sudo", "chmod", "777", mount_point], check=True)
            else:
                raise

    def cleanup_mounts(self):
        self._cleanup_mount(MOUNT_POINT)
        self._cleanup_mount(PKG_MOUNT_POINT)
        self.mount_active = False
        self.pkg_mount_active = False
        self._mounted_title_id = ""
        self._pkg_mounted_title_id = ""

    def ensure_mounted(self):
        if FUSE is None or not self.title_id or self.title_id == "IDLE":
            return
        if self.mount_active and self._mounted_title_id == self.title_id:
            return
        self._cleanup_mount(MOUNT_POINT)
        self._ensure_mount_dir(MOUNT_POINT)
        self.mount_active = True
        self._mounted_title_id = self.title_id

        def _run_fuse():
            try:
                FUSE(PS5GameFS(self), MOUNT_POINT, nothreads=False, foreground=True, ro=True)
            except Exception:
                pass
            finally:
                self.mount_active = False

        threading.Thread(target=_run_fuse, daemon=True).start()

    def ensure_pkg_mounted(self):
        if FUSE is None or not self.title_id or self.title_id == "IDLE":
            return
        if self.pkg_mount_active and self._pkg_mounted_title_id == self.title_id:
            return
        self._cleanup_mount(PKG_MOUNT_POINT)
        self._ensure_mount_dir(PKG_MOUNT_POINT)
        self.pkg_mount_active = True
        self._pkg_mounted_title_id = self.title_id

        def _run_pkg_fuse():
            try:
                FUSE(PS5PkgFS(self), PKG_MOUNT_POINT, nothreads=False, foreground=True, ro=True)
            except Exception:
                pass
            finally:
                self.pkg_mount_active = False

        threading.Thread(target=_run_pkg_fuse, daemon=True).start()

    def status(self) -> dict:
        return {
            "connected": self.connected,
            "title_id": self.title_id,
            "ps5_ip": self.ps5_ip,
            "hub_version": self.hub_version,
            "hub_build": self.hub_build,
            "hub_pid": self.hub_pid,
            "files_indexed": sum(1 for v in self.tree.values() if v >= 0),
            "bytes_pulled": self.bytes_pulled,
            "bytes_pushed": self.bytes_pushed,
            "mount_point": MOUNT_POINT if self.mount_active else None,
            "pkg_mount_point": PKG_MOUNT_POINT if self.pkg_mount_active else None,
            "pkg_files": {k.lstrip("/"): v for k, v in self.pkg_files.items()},
            "pkg_bytes_pulled": self.pkg_bytes_pulled,
            "pkg_bytes_pulled_mb": round(self.pkg_bytes_pulled / (1024 * 1024), 3),
            "last_seen": self.last_seen,
            "transfer": dict(self.transfer_state),
        }


class PS5GameFS(Operations):
    """Read-only FUSE filesystem backed by PS5ReverseBridge + Smart 256KB Cache."""

    def __init__(self, bridge: PS5ReverseBridge):
        self.bridge = bridge

    def getattr(self, path: str, fh=None):
        if path not in self.bridge.tree:
            raise FuseOSError(errno.ENOENT)
        sz = self.bridge.tree[path]
        now = int(time.time())
        if sz < 0:
            return {
                "st_mode": stat.S_IFDIR | 0o555,
                "st_nlink": 2,
                "st_size": 4096,
                "st_ctime": now,
                "st_mtime": now,
                "st_atime": now,
            }
        return {
            "st_mode": stat.S_IFREG | 0o444,
            "st_nlink": 1,
            "st_size": sz,
            "st_ctime": now,
            "st_mtime": now,
            "st_atime": now,
        }

    def readdir(self, path: str, fh):
        if path not in self.bridge.dirs:
            raise FuseOSError(errno.ENOENT)
        return [".", ".."] + self.bridge.dirs[path]

    def open(self, path: str, flags):
        if path not in self.bridge.tree or self.bridge.tree[path] < 0:
            raise FuseOSError(errno.ENOENT)
        return 0

    def read(self, path: str, size: int, offset: int, fh):
        try:
            return self.bridge.read_range(path, offset, size)
        except Exception:
            raise FuseOSError(errno.EIO)


class PS5PkgFS(Operations):
    """Zero-disk virtual FUSE filesystem exposing /mnt/ps5_pkg/app.pkg and patch.pkg."""

    def __init__(self, bridge: PS5ReverseBridge):
        self.bridge = bridge

    def getattr(self, path: str, fh=None):
        now = int(time.time())
        if path == "/":
            return {
                "st_mode": stat.S_IFDIR | 0o555,
                "st_nlink": 2,
                "st_size": 4096,
                "st_ctime": now,
                "st_mtime": now,
                "st_atime": now,
            }
        if path not in self.bridge.pkg_files:
            raise FuseOSError(errno.ENOENT)
        return {
            "st_mode": stat.S_IFREG | 0o444,
            "st_nlink": 1,
            "st_size": self.bridge.pkg_files[path],
            "st_ctime": now,
            "st_mtime": now,
            "st_atime": now,
        }

    def readdir(self, path: str, fh):
        if path != "/":
            raise FuseOSError(errno.ENOENT)
        return [".", ".."] + sorted(k.lstrip("/") for k in self.bridge.pkg_files)

    def open(self, path: str, flags):
        if path not in self.bridge.pkg_files:
            raise FuseOSError(errno.ENOENT)
        return 0

    def read(self, path: str, size: int, offset: int, fh):
        if path not in self.bridge.pkg_files:
            raise FuseOSError(errno.ENOENT)
        target = "patch" if path == "/patch.pkg" else "app"
        try:
            return self.bridge.read_pkg_range(target, offset, size)
        except Exception:
            raise FuseOSError(errno.EIO)
