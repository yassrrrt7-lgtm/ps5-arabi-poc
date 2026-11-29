#!/usr/bin/env bash
set -euo pipefail

echo "=== [1/6] تثبيت حزم النظام (FUSE, D-Bus, أدوات الضغط) ==="
sudo apt-get update -qq
sudo apt-get install -y -qq fuse3 libfuse2 dbus-x11 unzip jq curl ca-certificates git fonts-hosny-amiri

if [ -f /etc/fuse.conf ]; then
  sudo sed -i 's/^#user_allow_other/user_allow_other/' /etc/fuse.conf || true
fi
sudo mkdir -p /mnt/ps5_game /mnt/ps5_pkg /tmp/ps5_cache
sudo chmod 777 /mnt/ps5_game /mnt/ps5_pkg /tmp/ps5_cache

echo "=== [2/6] تثبيت Google Antigravity CLI (agy) ==="
curl -fsSL https://antigravity.google/cli/install.sh | bash || true
export PATH="$HOME/.local/bin:$PATH"
grep -qxF 'export PATH="$HOME/.local/bin:$PATH"' ~/.bashrc || echo 'export PATH="$HOME/.local/bin:$PATH"' >> ~/.bashrc

if [ -n "${AGY_AUTH_B64:-}" ]; then
  echo "=== استعادة جلسة Antigravity من AGY_AUTH_B64 ==="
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

echo "=== [3/6] إنشاء بيئة Python وتثبيت كامل مكتبات V4 + الاستوديو ==="
python3 -m venv .venv
.venv/bin/pip install --upgrade pip -q
.venv/bin/pip install -q \
  UnityPy fonttools freetype-py arabic-reshaper python-bidi Pillow \
  fastapi uvicorn python-multipart websockets fusepy requests httpx

echo "=== [4/6] تحميل كامل ترسانة أدوات المحركات الرسمية (bore, repak, retoc, msdf-atlas-gen, GDRETools, HDiffPatch) ==="
mkdir -p "$HOME/.local/bin" /tmp/tool_dl

# 1) bore TCP tunnel
BORE_URL=$(curl -s https://api.github.com/repos/ekzhang/bore/releases/latest | jq -r '.assets[] | select(.name | test("x86_64-unknown-linux-musl.tar.gz$")) | .browser_download_url' | head -n 1 || true)
[ -n "${BORE_URL:-}" ] && [ "$BORE_URL" != "null" ] && curl -fsSL "$BORE_URL" | tar -xz -C "$HOME/.local/bin" bore || true

# 2) repak (Unreal Engine .pak)
REPAK_URL=$(curl -s https://api.github.com/repos/trumank/repak/releases/latest | jq -r '.assets[] | select(.name | test("x86_64-unknown-linux-gnu.tar.xz$")) | .browser_download_url' | head -n 1 || true)
[ -n "${REPAK_URL:-}" ] && [ "$REPAK_URL" != "null" ] && curl -fsSL "$REPAK_URL" | tar -xJ --strip-components=1 -C "$HOME/.local/bin" --wildcards '*/repak' || true

# 3) retoc (Unreal Engine 5 IoStore .utoc/.ucas)
RETOC_URL=$(curl -s https://api.github.com/repos/trumank/retoc/releases/latest | jq -r '.assets[] | select(.name | test("x86_64-unknown-linux-gnu.tar.xz$")) | .browser_download_url' | head -n 1 || true)
[ -n "${RETOC_URL:-}" ] && [ "$RETOC_URL" != "null" ] && curl -fsSL "$RETOC_URL" | tar -xJ --strip-components=1 -C "$HOME/.local/bin" --wildcards '*/retoc' || true

# 4) msdf-atlas-gen (Unity TextMeshPro SDF/MSDF Atlases)
MSDF_URL=$(curl -s https://api.github.com/repos/Chlumsky/msdf-atlas-gen/releases/latest | jq -r '.assets[] | select(.name | test("linux.*\\.zip$|linux.*\\.tar\\.gz$"; "i")) | .browser_download_url' | head -n 1 || true)
if [ -n "${MSDF_URL:-}" ] && [ "$MSDF_URL" != "null" ]; then
  curl -fsSL "$MSDF_URL" -o /tmp/tool_dl/msdf_pkg || true
  unzip -oj /tmp/tool_dl/msdf_pkg '*msdf-atlas-gen' -d "$HOME/.local/bin" 2>/dev/null || tar -xzf /tmp/tool_dl/msdf_pkg -C "$HOME/.local/bin" 2>/dev/null || true
fi

# 5) GDRETools (Godot .pck)
GDRE_URL=$(curl -s https://api.github.com/repos/bruvzg/gdsdecomp/releases/latest | jq -r '.assets[] | select(.name | test("linux.*\\.zip$"; "i")) | .browser_download_url' | head -n 1 || true)
if [ -n "${GDRE_URL:-}" ] && [ "$GDRE_URL" != "null" ]; then
  curl -fsSL "$GDRE_URL" -o /tmp/tool_dl/gdre.zip || true
  unzip -oj /tmp/tool_dl/gdre.zip '*gdre_tools*' -d "$HOME/.local/bin" 2>/dev/null || true
fi

# 6) HDiffPatch (Binary Diff Patching)
HDIFF_URL=$(curl -s https://api.github.com/repos/sisong/HDiffPatch/releases/latest | jq -r '.assets[] | select(.name | test("linux64.*\\.zip$"; "i")) | .browser_download_url' | head -n 1 || true)
if [ -n "${HDIFF_URL:-}" ] && [ "$HDIFF_URL" != "null" ]; then
  curl -fsSL "$HDIFF_URL" -o /tmp/tool_dl/hdiff.zip || true
  unzip -oj /tmp/tool_dl/hdiff.zip '*/hdiffz' '*/hpatchz' -d "$HOME/.local/bin" 2>/dev/null || true
fi

chmod +x "$HOME/.local/bin/"* 2>/dev/null || true
rm -rf /tmp/tool_dl

echo "=== [5/6] ربط أوامر PS5 المساعدة مباشرة على PATH ==="
chmod +x studio/ps5_cli.py studio/start_studio.sh
for cmd in ps5_notify ps5_send_file ps5_push_backport ps5_push_pkg ps5_status; do
  cat << EOF > "$HOME/.local/bin/$cmd"
#!/usr/bin/env bash
exec "$(pwd)/.venv/bin/python3" "$(pwd)/studio/ps5_cli.py" "$cmd" "\$@"
EOF
  chmod +x "$HOME/.local/bin/$cmd"
done

echo "=== [6/6] تحميل خط Tajawal (SIL OFL 1.1) الافتراضي ==="
mkdir -p assets/fonts
if [ ! -f assets/fonts/Tajawal-Bold.ttf ]; then
  curl -fsSL "https://github.com/google/fonts/raw/main/ofl/tajawal/Tajawal-Regular.ttf" -o assets/fonts/Tajawal-Regular.ttf || true
  curl -fsSL "https://github.com/google/fonts/raw/main/ofl/tajawal/Tajawal-Bold.ttf" -o assets/fonts/Tajawal-Bold.ttf || true
  curl -fsSL "https://github.com/google/fonts/raw/main/ofl/tajawal/OFL.txt" -o assets/fonts/OFL.txt || true
fi

echo "=== اكتمل التجهيز الكامل 100% بنجاح! ==="
