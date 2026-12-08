#!/usr/bin/env bash
set -euo pipefail

REPO="/mnt/d/BaiduNetdiskDownload/wushuang7/dw8-recomp"
export DEBIAN_FRONTEND=noninteractive

echo "=== [1/3] Installing OpenJDK 25 (required by Ghidra 12.2) ==="
if [[ ! -d /usr/lib/jvm/java-25-openjdk-amd64 ]]; then
    apt-get install -y -qq openjdk-25-jdk-headless
fi

cat > /etc/profile.d/ghidra.sh <<'EOF'
export GHIDRA_INSTALL_DIR=/opt/ghidra/current
export JAVA_HOME=/usr/lib/jvm/java-25-openjdk-amd64
export PATH="$JAVA_HOME/bin:$GHIDRA_INSTALL_DIR/support:$PATH"
EOF
chmod +x /etc/profile.d/ghidra.sh

export GHIDRA_INSTALL_DIR=/opt/ghidra/current
export JAVA_HOME=/usr/lib/jvm/java-25-openjdk-amd64
export PATH="$JAVA_HOME/bin:$GHIDRA_INSTALL_DIR/support:/usr/local/bin:/usr/bin:/bin"

echo "Java: $(java -version 2>&1 | head -n 1)"
echo "Ghidra: $(readlink -f /opt/ghidra/current)"

echo "=== [2/3] Verifying rea doctor (Ghidra 12.2 provider) ==="
rea doctor --json | python3 -c '
import sys, json
d = json.load(sys.stdin)
for p in d.get("providerInspections", []):
    if p["id"] == "ghidra":
        print(json.dumps(p, indent=2))
' || true

echo "=== [3/3] Running Phase 1 Ghidra Headless Analysis + pcrecomp PoC ==="
sed -i 's/\r$//' "$REPO/tools/run_phase1_analysis.sh"
bash "$REPO/tools/run_phase1_analysis.sh"
