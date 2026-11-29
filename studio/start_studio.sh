#!/usr/bin/env bash
set -euo pipefail

export PATH="$HOME/.local/bin:$PATH"
if [ -z "${DBUS_SESSION_BUS_ADDRESS:-}" ] && command -v dbus-launch >/dev/null 2>&1; then
  eval "$(dbus-launch --sh-syntax)"
fi

# إيقاف أي نسخة سابقة للخادم
pkill -f "studio/server.py" 2>/dev/null || true
pkill -f "bore local 9001" 2>/dev/null || true

# تشغيل نفق TCP العكسي (bore) للاتصال المباشر بالسوني على المنفذ 9001
if command -v bore >/dev/null 2>&1; then
  nohup bore local 9001 --to bore.pub > /tmp/bore_tunnel.log 2>&1 &
fi

# تشغيل خادم واجهة PS5 Arabi Studio على المنفذ 3000
nohup .venv/bin/python3 studio/server.py > /tmp/studio_server.log 2>&1 &

echo "✅ PS5 Arabi Studio يعمل الآن على المنفذ 3000"
