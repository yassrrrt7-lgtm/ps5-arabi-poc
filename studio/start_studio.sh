#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")/.."
export PATH="$HOME/.local/bin:$PATH"
if [ -z "${DBUS_SESSION_BUS_ADDRESS:-}" ] && command -v dbus-launch >/dev/null 2>&1; then
  eval "$(dbus-launch --sh-syntax)"
fi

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

# إيقاف أي نسخة سابقة للخادم أو حلقات المراقبة
for pidfile in /tmp/bore_loop.pid /tmp/server_loop.pid; do
  if [ -f "$pidfile" ]; then
    old_pid=$(cat "$pidfile" 2>/dev/null || true)
    if [ -n "${old_pid:-}" ] && [ "$old_pid" != "$$" ]; then
      kill "$old_pid" 2>/dev/null || true
    fi
    rm -f "$pidfile"
  fi
done
pkill -f "studio/server.py" 2>/dev/null || true
pkill -f "bore local 9001" 2>/dev/null || true
sleep 1

# تشغيل نفق TCP العكسي (bore) بمنفذ ثابت 47855 داخل حلقة إعادة تشغيل تلقائية (مع fallback لمنفذ تلقائي فقط عند انشغال 47855)
if command -v bore >/dev/null 2>&1; then
  nohup bash -c '
    echo $$ > /tmp/bore_loop.pid
    while true; do
      : > /tmp/bore_tunnel.log
      bore local 9001 --to bore.pub --port 47855 >> /tmp/bore_tunnel.log 2>&1 || true
      if ! grep -q "listening at bore\.pub:47855" /tmp/bore_tunnel.log 2>/dev/null; then
        : > /tmp/bore_tunnel.log
        bore local 9001 --to bore.pub >> /tmp/bore_tunnel.log 2>&1 || true
      fi
      sleep 2
    done
  ' > /tmp/bore_supervisor.log 2>&1 &
fi

# تشغيل خادم واجهة PS5 Arabi Studio على المنفذ 3000 داخل حلقة إعادة تشغيل تلقائية
nohup bash -c '
  echo $$ > /tmp/server_loop.pid
  while true; do
    .venv/bin/python3 studio/server.py >> /tmp/studio_server.log 2>&1 || true
    sleep 2
  done
' > /tmp/server_supervisor.log 2>&1 &

echo "✅ PS5 Arabi Studio يعمل الآن على المنفذ 3000 (مع مراقبة تلقائية للنفق والخادم)"
