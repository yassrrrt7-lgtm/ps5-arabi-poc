#!/usr/bin/env bash
# Headless Google Drive OAuth helper for rclone via iPhone Safari.
# Usage:
#   ./studio/link_gdrive_iphone.sh              # Interactive mode
#   ./studio/link_gdrive_iphone.sh start        # Start local auth server & print Google OAuth URL
#   ./studio/link_gdrive_iphone.sh complete URL # Complete auth with callback URL from iPhone

set -euo pipefail

REMOTE_NAME="gdrive"
AUTH_HOST="127.0.0.1:53682"
PID_FILE="/tmp/rclone_gdrive_auth.pid"
LOG_FILE="/tmp/rclone_gdrive_auth.log"
RCLONE_CONF="${HOME}/.config/rclone/rclone.conf"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"

if [ -f "${REPO_ROOT}/.env" ]; then
  set -a
  # shellcheck disable=SC1091
  source "${REPO_ROOT}/.env"
  set +a
fi

start_server() {
  if [ -f "$PID_FILE" ] && kill -0 "$(cat "$PID_FILE")" 2>/dev/null; then
    kill "$(cat "$PID_FILE")" 2>/dev/null || true
    sleep 1
  fi
  rm -f "$PID_FILE" "$LOG_FILE"

  if [ -n "${GDRIVE_CLIENT_ID:-}" ] && [ -n "${GDRIVE_CLIENT_SECRET:-}" ]; then
    rclone authorize "drive" "$GDRIVE_CLIENT_ID" "$GDRIVE_CLIENT_SECRET" --auth-no-open-browser >"$LOG_FILE" 2>&1 &
  else
    rclone authorize "drive" --auth-no-open-browser >"$LOG_FILE" 2>&1 &
  fi
  local pid=$!
  echo "$pid" >"$PID_FILE"

  local local_auth_url=""
  for _ in $(seq 1 30); do
    if grep -qE "http://127\.0\.0\.1:53682/auth\?state=[^[:space:]]+" "$LOG_FILE"; then
      local_auth_url=$(grep -oE "http://127\.0\.0\.1:53682/auth\?state=[^[:space:]]+" "$LOG_FILE" | head -n 1)
      break
    fi
    sleep 0.3
  done

  if [ -z "$local_auth_url" ]; then
    echo "ERROR: rclone authorize did not expose local auth URL." >&2
    cat "$LOG_FILE" >&2 || true
    exit 1
  fi

  local google_url=""
  for _ in $(seq 1 20); do
    google_url=$(curl -s -D - -o /dev/null "$local_auth_url" 2>/dev/null | awk 'tolower($0) ~ /^location:/ {print $2}' | tr -d '\r\n' || true)
    if [ -n "$google_url" ]; then
      break
    fi
    sleep 0.2
  done
  if [ -z "$google_url" ]; then
    echo "ERROR: Failed to extract Location header from $local_auth_url" >&2
    kill "$pid" 2>/dev/null || true
    exit 1
  fi

  echo "OAUTH_URL=${google_url}"
}

complete_auth() {
  local callback_url="$1"
  if [ -z "$callback_url" ]; then
    echo "ERROR: Callback URL is required." >&2
    exit 1
  fi

  # Normalize host in case user pasted localhost instead of 127.0.0.1
  callback_url="${callback_url/http:\/\/localhost:53682/http:\/\/127.0.0.1:53682}"

  curl -fsS "$callback_url" >/dev/null || true

  local token_json=""
  for _ in $(seq 1 30); do
    if grep -q '"access_token"' "$LOG_FILE"; then
      token_json=$(awk '/^--->$/{flag=1;next}/^<---End paste$/{flag=0}flag' "$LOG_FILE" | tr -d '\r\n')
      if [ -n "$token_json" ]; then
        break
      fi
    fi
    sleep 0.3
  done

  if [ -z "$token_json" ]; then
    echo "ERROR: Failed to obtain OAuth token from rclone log." >&2
    cat "$LOG_FILE" >&2 || true
    exit 1
  fi

  mkdir -p "$(dirname "$RCLONE_CONF")"
  if [ -n "${GDRIVE_CLIENT_ID:-}" ] && [ -n "${GDRIVE_CLIENT_SECRET:-}" ]; then
    rclone config create "$REMOTE_NAME" drive \
      client_id "$GDRIVE_CLIENT_ID" \
      client_secret "$GDRIVE_CLIENT_SECRET" \
      token "$token_json" --non-interactive >/dev/null
  else
    rclone config create "$REMOTE_NAME" drive token "$token_json" --non-interactive >/dev/null
  fi
  chmod 600 "$RCLONE_CONF"

  if [ -f "$PID_FILE" ]; then
    kill "$(cat "$PID_FILE")" 2>/dev/null || true
  fi
  rm -f "$PID_FILE" "$LOG_FILE"

  echo "RCLONE_CONF_SAVED=${RCLONE_CONF}"
}

MODE="${1:-interactive}"
case "$MODE" in
  start)
    start_server
    if [ "${2:-}" = "--wait" ] && [ -f "$PID_FILE" ]; then
      wait "$(cat "$PID_FILE")" 2>/dev/null || true
    fi
    ;;
  complete)
    complete_auth "${2:-}"
    ;;
  interactive)
    start_server
    echo ""
    echo "افتح الرابط أعلاه في Safari على الآيفون، ثم الصق رابط الإرجاع (http://127.0.0.1:53682/?state=...&code=...) هنا:"
    read -r USER_CALLBACK
    complete_auth "$USER_CALLBACK"
    ;;
  *)
    echo "Usage: $0 [interactive|start [--wait]|complete <callback_url>]" >&2
    exit 1
    ;;
esac
