#!/usr/bin/env bash
set -euo pipefail

echo "=== [1/5] Installing base build tools, OpenJDK 21, clang, cmake, ninja ==="
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y -qq \
    ca-certificates curl wget unzip xz-utils git \
    openjdk-25-jdk-headless \
    build-essential clang lld cmake ninja-build pkg-config \
    python3 python3-pip python3-venv

echo "=== [2/5] Installing Node.js 22 LTS ==="
NEED_NODE=1
if command -v node >/dev/null 2>&1; then
    NODE_VER=$(node -v)
    echo "Found existing node: $NODE_VER"
    if [[ "$NODE_VER" == v22.* || "$NODE_VER" == v24.* || "$NODE_VER" == v26.* ]]; then
        NEED_NODE=0
    fi
fi

if [[ "$NEED_NODE" -eq 1 ]]; then
    NODE_VER=$(curl -fsSL https://nodejs.org/dist/index.json | python3 -c '
import sys, json
for item in json.load(sys.stdin):
    if item["version"].startswith("v22."):
        print(item["version"])
        break
')
    echo "Downloading Node.js $NODE_VER..."
    curl -fsSL "https://nodejs.org/dist/${NODE_VER}/node-${NODE_VER}-linux-x64.tar.xz" -o /tmp/node.tar.xz
    tar -xJf /tmp/node.tar.xz -C /usr/local --strip-components=1
    rm -f /tmp/node.tar.xz
fi
echo "Node: $(node -v) | npm: $(npm -v)"

echo "=== [3/5] Installing latest Ghidra into /opt/ghidra ==="
mkdir -p /opt/ghidra
if [[ ! -x /opt/ghidra/current/support/analyzeHeadless ]]; then
    GHIDRA_URL=$(curl -fsSL https://api.github.com/repos/NationalSecurityAgency/ghidra/releases/latest | python3 -c '
import sys, json
d = json.load(sys.stdin)
for a in d.get("assets", []):
    if a["name"].endswith(".zip"):
        print(a["browser_download_url"])
        break
')
    echo "Downloading Ghidra from: $GHIDRA_URL"
    curl -fL --retry 3 "$GHIDRA_URL" -o /tmp/ghidra.zip
    rm -rf /opt/ghidra/ghidra_*
    unzip -q /tmp/ghidra.zip -d /opt/ghidra
    rm -f /tmp/ghidra.zip
    GHIDRA_DIR=$(find /opt/ghidra -maxdepth 1 -type d -name 'ghidra_*' | head -n 1)
    ln -sfn "$GHIDRA_DIR" /opt/ghidra/current
fi

cat > /etc/profile.d/ghidra.sh <<'EOF'
export GHIDRA_INSTALL_DIR=/opt/ghidra/current
export PATH="$GHIDRA_INSTALL_DIR/support:$PATH"
EOF
chmod +x /etc/profile.d/ghidra.sh
export GHIDRA_INSTALL_DIR=/opt/ghidra/current
export PATH="$GHIDRA_INSTALL_DIR/support:$PATH"
echo "Ghidra installed at: $(readlink -f /opt/ghidra/current)"

echo "=== [4/5] Installing morluto/rea (rea-agents) ==="
npm install -g rea-agents@latest
echo "rea-agents version: $(rea-agents --version 2>/dev/null || echo installed)"

echo "=== [5/5] Verifying rea-agents doctor ==="
rea-agents doctor --json || true
echo "=== WSL2 Environment Setup Complete ==="
