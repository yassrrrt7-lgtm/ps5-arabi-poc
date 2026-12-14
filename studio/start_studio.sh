#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")/.."
export PATH="$HOME/.local/bin:$PATH"
if [ -z "${DBUS_SESSION_BUS_ADDRESS:-}" ] && command -v dbus-launch >/dev/null 2>&1; then
  eval "$(dbus-launch --sh-syntax)"
fi

# Prevent simultaneous execution race between postStartCommand and postAttachCommand
LOCK_FILE="/tmp/studio_start.lock"
exec 9>"$LOCK_FILE"
flock -w 30 9 || true

SERVER_PID_FILE="/tmp/studio_server.pid"
BORE_PID_FILE="/tmp/studio_bore.pid"
MAX_LOG_BYTES=$((5 * 1024 * 1024))
export BORE_HOST="${BORE_HOST:-141.147.135.41}"

# تنظيف آمن لملفات القطع المؤقتة القديمة في /tmp (أكبر من 24 ساعة)
if [ -d /tmp/ps5_upload_chunks ]; then
  find /tmp/ps5_upload_chunks -type f -mmin +1440 -delete 2>/dev/null || true
  find /tmp/ps5_upload_chunks -mindepth 1 -type d -empty -delete 2>/dev/null || true
fi

# ضمان توفر أوامر ps5_* على PATH
mkdir -p "$HOME/.local/bin"
for cmd_name in ps5_notify ps5_send_file ps5_push_backport ps5_list_backport ps5_delete_backport ps5_push_pkg ps5_pull_file ps5_status; do
  cat > "$HOME/.local/bin/$cmd_name" <<EOF
#!/usr/bin/env bash
exec /workspaces/ps5-arabi-poc/.venv/bin/python3 /workspaces/ps5-arabi-poc/studio/ps5_cli.py $cmd_name "\$@"
EOF
  chmod +x "$HOME/.local/bin/$cmd_name"
done

is_pid_alive() {
  local pid_file="$1"
  if [ -f "$pid_file" ]; then
    local pid
    pid=$(cat "$pid_file" 2>/dev/null || true)
    if [ -n "${pid:-}" ] && kill -0 "$pid" 2>/dev/null; then
      return 0
    fi
  fi
  return 1
}

# تنظيف أي نقاط FUSE معلّقة أو عمليات قديمة قبل الإقلاع عند الحاجة
if ! is_pid_alive "$SERVER_PID_FILE"; then
  fusermount -uz /mnt/ps5_game 2>/dev/null || umount -l /mnt/ps5_game 2>/dev/null || true
  fusermount -uz /mnt/ps5_pkg 2>/dev/null || umount -l /mnt/ps5_pkg 2>/dev/null || true
  pkill -f "uvicorn" 2>/dev/null || true
  pkill -f "studio/server.py" 2>/dev/null || true
fi
if ! is_pid_alive "$BORE_PID_FILE"; then
  pkill -f "bore local 9001" 2>/dev/null || true
fi

rotate_log_if_needed() {
  local log_file="$1"
  local max_bytes="$2"
  if [ -f "$log_file" ]; then
    local sz
    sz=$(wc -c < "$log_file" 2>/dev/null || echo 0)
    if [ "$sz" -gt "$max_bytes" ]; then
      local keep_line=""
      keep_line=$(grep -m1 "listening at bore\.pub:" "$log_file" 2>/dev/null || true)
      tail -c $((1024 * 1024)) "$log_file" > "${log_file}.tmp" 2>/dev/null || : > "${log_file}.tmp"
      if [ -n "$keep_line" ] && ! grep -q "listening at bore\.pub:" "${log_file}.tmp" 2>/dev/null; then
        { printf '%s\n' "$keep_line"; cat "${log_file}.tmp"; } > "${log_file}.new"
        mv -f "${log_file}.new" "$log_file"
        rm -f "${log_file}.tmp"
      else
        mv -f "${log_file}.tmp" "$log_file"
      fi
    fi
  fi
}

# استعادة جلسة Antigravity تلقائياً إذا كان AGY_AUTH_B64 مضبوطاً
if [ -n "${AGY_AUTH_B64:-}" ]; then
  mkdir -p "$HOME/.gemini/antigravity-cli"
  TMP_AUTH_BIN="/tmp/agy_auth_restore.bin"
  if printf '%s' "$AGY_AUTH_B64" | tr -d '\n\r ' | base64 -d > "$TMP_AUTH_BIN" 2>/dev/null; then
    if tar -tzf "$TMP_AUTH_BIN" >/dev/null 2>&1; then
      if tar -tzf "$TMP_AUTH_BIN" | grep -qE '^(\./)?\.gemini/'; then
        tar -xzf "$TMP_AUTH_BIN" -C "$HOME"
      else
        tar -xzf "$TMP_AUTH_BIN" -C "$HOME/.gemini"
      fi
    elif tar -tf "$TMP_AUTH_BIN" >/dev/null 2>&1; then
      if tar -tf "$TMP_AUTH_BIN" | grep -qE '^(\./)?\.gemini/'; then
        tar -xf "$TMP_AUTH_BIN" -C "$HOME"
      else
        tar -xf "$TMP_AUTH_BIN" -C "$HOME/.gemini"
      fi
    elif head -c 1 "$TMP_AUTH_BIN" | grep -q '{'; then
      cp "$TMP_AUTH_BIN" "$HOME/.gemini/antigravity-cli/antigravity-oauth-token"
    fi
    chmod 700 "$HOME/.gemini" "$HOME/.gemini/antigravity-cli" 2>/dev/null || true
    chmod 600 "$HOME/.gemini/antigravity-cli/antigravity-oauth-token" 2>/dev/null || true
  fi
  rm -f "$TMP_AUTH_BIN"
fi

# تحديث أداة Antigravity CLI (agy) تلقائياً بمهلة قصيرة غير معطّلة للإقلاع (<= 20 ثانية)
if command -v agy >/dev/null 2>&1; then
  echo "🔄 فحص تحديثات Antigravity CLI (agy)..."
  if timeout 18 agy update >/tmp/agy_update.log 2>&1; then
    echo "✅ agy محدّثة ($(agy --version 2>/dev/null || echo 'ok'))"
  else
    echo "⚠️ تعذّر أو انتهت مهلة تحديث agy (سيتم المتابعة بالإصدار الحالي)"
  fi
fi

# استعادة حزمة أدوات CLI (/tmp/ps5_work/tools) بشكل غير معطّل للإقلاع عند غيابها
export PATH="/tmp/ps5_work/tools:$PATH"
if [ ! -x /tmp/ps5_work/tools/msdf-atlas-gen ] || [ ! -x /tmp/ps5_work/tools/repak ]; then
  if command -v rclone >/dev/null 2>&1; then
    (
      mkdir -p /tmp/ps5_work/tools
      if rclone copyto gdrive:PS5_Arabi_Workshop/tools/arabi_toolchain_linux_x64.tar.zst /tmp/ps5_work/arabi_toolchain_linux_x64.tar.zst --contimeout 10s --timeout 60s >/dev/null 2>&1; then
        tar --zstd -xf /tmp/ps5_work/arabi_toolchain_linux_x64.tar.zst -C /tmp/ps5_work/tools 2>/dev/null || true
        rm -f /tmp/ps5_work/arabi_toolchain_linux_x64.tar.zst
        chmod +x /tmp/ps5_work/tools/msdf-atlas-gen /tmp/ps5_work/tools/repak /tmp/ps5_work/tools/ffdec 2>/dev/null || true
      fi
    ) >/tmp/ps5_tools_restore.log 2>&1 &
  fi
fi

# 1. Start bore reverse TCP tunnel supervisor (only if not already alive via PID lock)
if command -v bore >/dev/null 2>&1; then
  if is_pid_alive "$BORE_PID_FILE"; then
    echo "ℹ️ نفق bore يعمل مسبقاً (PID $(cat "$BORE_PID_FILE"))"
  else
    rm -f "$BORE_PID_FILE"
    rotate_log_if_needed /tmp/bore_tunnel.log "$MAX_LOG_BYTES"
    rotate_log_if_needed /tmp/bore_supervisor.log "$MAX_LOG_BYTES"
    nohup bash -c '
      echo $$ > /tmp/studio_bore.pid
      rotate_fn() {
        local lf="$1"
        if [ -f "$lf" ] && [ "$(wc -c < "$lf" 2>/dev/null || echo 0)" -gt 5242880 ]; then
          local ep
          ep=$(grep -m1 "listening at bore\.pub:" "$lf" 2>/dev/null || true)
          tail -c 1048576 "$lf" > "${lf}.tmp" 2>/dev/null || : > "${lf}.tmp"
          if [ -n "$ep" ] && ! grep -q "listening at bore\.pub:" "${lf}.tmp" 2>/dev/null; then
            { printf "%s\n" "$ep"; cat "${lf}.tmp"; } > "$lf"
            rm -f "${lf}.tmp"
          else
            mv -f "${lf}.tmp" "$lf"
          fi
        fi
      }
      while true; do
        rotate_fn /tmp/bore_tunnel.log
        rotate_fn /tmp/bore_supervisor.log
        got_static=0
        for attempt in 1 2 3 4 5; do
          : > /tmp/bore_tunnel.log
          bore local 9001 --to "$BORE_HOST" --port 47855 >> /tmp/bore_tunnel.log 2>&1 || true
          if grep -q "listening at ${BORE_HOST}:47855" /tmp/bore_tunnel.log 2>/dev/null; then
            got_static=1
            break
          fi
          if [ "$attempt" -lt 5 ]; then
            sleep 3
          fi
        done
        if [ "$got_static" -eq 0 ]; then
          : > /tmp/bore_tunnel.log
          bore local 9001 --to "$BORE_HOST" >> /tmp/bore_tunnel.log 2>&1 || true
        fi
        sleep 3
      done
    ' >> /tmp/bore_supervisor.log 2>&1 &
  fi
fi

# 2. Start PS5 Arabi Studio server supervisor (only if not already alive via PID lock)
if is_pid_alive "$SERVER_PID_FILE"; then
  echo "ℹ️ خادم PS5 Arabi Studio يعمل مسبقاً (PID $(cat "$SERVER_PID_FILE"))"
else
  rm -f "$SERVER_PID_FILE"
  rotate_log_if_needed /tmp/studio_server.log "$MAX_LOG_BYTES"
  rotate_log_if_needed /tmp/server_supervisor.log "$MAX_LOG_BYTES"
  nohup bash -c '
    echo $$ > /tmp/studio_server.pid
    rotate_srv_log() {
      local lf="$1"
      if [ -f "$lf" ] && [ "$(wc -c < "$lf" 2>/dev/null || echo 0)" -gt 5242880 ]; then
        tail -c 1048576 "$lf" > "${lf}.tmp" 2>/dev/null || : > "${lf}.tmp"
        mv -f "${lf}.tmp" "$lf"
      fi
    }
    while true; do
      rotate_srv_log /tmp/studio_server.log
      rotate_srv_log /tmp/server_supervisor.log
      .venv/bin/python3 studio/server.py >> /tmp/studio_server.log 2>&1 || true
      sleep 2
    done
  ' >> /tmp/server_supervisor.log 2>&1 &
fi

# 3. Wait until http://127.0.0.1:3000/health responds 200 OK
HEALTH_URL="http://127.0.0.1:3000/health"
READY=0
for _ in $(seq 1 60); do
  if .venv/bin/python3 -c "import urllib.request, json; r=urllib.request.urlopen('$HEALTH_URL', timeout=2); d=json.loads(r.read()); assert r.status==200 and d.get('ok')" >/dev/null 2>&1; then
    READY=1
    break
  fi
  sleep 0.5
done

if [ "$READY" -ne 1 ]; then
  echo "❌ تعذّر التحقق من جاهزية الخادم على $HEALTH_URL" >&2
  exit 1
fi

echo "✅ PS5 Arabi Studio جاهز على المنفذ 3000 (اجتاز فحص /health بنجاح)"
