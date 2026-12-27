#!/usr/bin/env bash
# tools/android/init_personal_keystore.sh
#
# One-time initializer for the permanent personal Y700 signing keystore
# (Phase A WP-A7 / M1.7, D-05, AUDIT #28d).
#
# Creates:
#   - Keystore:   ~/.dw8_y700_personal.jks   (RSA-2048, 10000 days, alias dw8_y700_personal, chmod 600)
#   - Pass file:  ~/.dw8_y700_personal.pass  (outside repo, chmod 600)
#   - Anchor:     tools/android/expected_signing_cert_sha256.txt (normalized 64-hex public fingerprint only)
#
# Never commits private keys or passwords. Refuse to overwrite an existing keystore
# unless DW8_FORCE_REGEN_KEYSTORE=1 is explicitly provided.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"

KEYSTORE_PATH="${DW8_KEYSTORE_PATH:-${HOME}/.dw8_y700_personal.jks}"
PASS_FILE="${DW8_KEYSTORE_PASS_FILE:-${HOME}/.dw8_y700_personal.pass}"
KEY_ALIAS="${DW8_KEY_ALIAS:-dw8_y700_personal}"
ANCHOR_FILE="${SCRIPT_DIR}/expected_signing_cert_sha256.txt"
DNAME="${DW8_KEYSTORE_DNAME:-CN=DW8-Recomp Y700 Personal,O=Personal,C=US}"

if [[ -z "${JAVA_HOME:-}" && -d /usr/lib/jvm/java-21-openjdk-amd64 ]]; then
    JAVA_HOME="/usr/lib/jvm/java-21-openjdk-amd64"
fi
KEYTOOL_BIN="${JAVA_HOME:+${JAVA_HOME}/bin/}keytool"
if ! command -v "${KEYTOOL_BIN}" >/dev/null 2>&1; then
    KEYTOOL_BIN="keytool"
fi
if ! command -v "${KEYTOOL_BIN}" >/dev/null 2>&1; then
    echo "[init_keystore] ERROR: keytool not found in PATH or JAVA_HOME" >&2
    exit 1
fi

# Safety guard: refuse placing private key or password inside the git repository
REAL_REPO="$(realpath -m "${REPO_ROOT}")"
REAL_KS="$(realpath -m "${KEYSTORE_PATH}")"
REAL_PF="$(realpath -m "${PASS_FILE}")"
if [[ "${REAL_KS}" == "${REAL_REPO}/"* ]]; then
    echo "[init_keystore] ERROR: Refusing to create keystore inside repo: ${REAL_KS}" >&2
    exit 1
fi
if [[ "${REAL_PF}" == "${REAL_REPO}/"* ]]; then
    echo "[init_keystore] ERROR: Refusing to create password file inside repo: ${REAL_PF}" >&2
    exit 1
fi

if [[ -e "${KEYSTORE_PATH}" && "${DW8_FORCE_REGEN_KEYSTORE:-0}" != "1" ]]; then
    echo "[init_keystore] Existing keystore detected: ${KEYSTORE_PATH} (will NOT overwrite)."
    if [[ ! -s "${PASS_FILE}" && -z "${DW8_KEYSTORE_PASS:-}" ]]; then
        echo "[init_keystore] ERROR: Set DW8_KEYSTORE_PASS or provide ${PASS_FILE} to extract fingerprint." >&2
        exit 1
    fi
else
    if [[ -n "${DW8_KEYSTORE_PASS:-}" ]]; then
        KS_PASS="${DW8_KEYSTORE_PASS}"
    elif [[ -s "${PASS_FILE}" ]]; then
        KS_PASS="$(tr -d '\r\n' < "${PASS_FILE}")"
    else
        KS_PASS="$(python3 -c 'import secrets; print(secrets.token_urlsafe(32))')"
    fi
    if [[ ${#KS_PASS} -lt 12 ]]; then
        echo "[init_keystore] ERROR: Keystore password must be at least 12 characters." >&2
        exit 1
    fi

    mkdir -p "$(dirname "${PASS_FILE}")" "$(dirname "${KEYSTORE_PATH}")"
    umask 077
    printf '%s\n' "${KS_PASS}" > "${PASS_FILE}"
    chmod 600 "${PASS_FILE}"

    rm -f "${KEYSTORE_PATH}"
    "${KEYTOOL_BIN}" -genkeypair -noprompt \
        -keystore "${KEYSTORE_PATH}" \
        -storetype JKS \
        -storepass:file "${PASS_FILE}" \
        -alias "${KEY_ALIAS}" \
        -keypass:file "${PASS_FILE}" \
        -keyalg RSA \
        -keysize 2048 \
        -validity 10000 \
        -dname "${DNAME}" >/dev/null
    chmod 600 "${KEYSTORE_PATH}"
    echo "[init_keystore] Created personal keystore: ${KEYSTORE_PATH} (alias=${KEY_ALIAS}, RSA-2048, 10000d, mode 600)"
    echo "[init_keystore] Stored password outside repo: ${PASS_FILE} (mode 600)"
fi

# Extract public SHA-256 certificate fingerprint (normalized 64-char lowercase hex, no colons)
if [[ -s "${PASS_FILE}" ]]; then
    CERT_INFO="$("${KEYTOOL_BIN}" -list -v -keystore "${KEYSTORE_PATH}" -alias "${KEY_ALIAS}" -storepass:file "${PASS_FILE}")"
else
    CERT_INFO="$("${KEYTOOL_BIN}" -list -v -keystore "${KEYSTORE_PATH}" -alias "${KEY_ALIAS}" -storepass:env DW8_KEYSTORE_PASS)"
fi

FP_HEX="$(printf '%s\n' "${CERT_INFO}" | python3 -c '
import re, sys
txt = sys.stdin.read()
m = re.search(r"SHA256:\s*([0-9A-Fa-f:]+)", txt)
if not m:
    sys.stderr.write("[init_keystore] ERROR: SHA256 fingerprint not found in keytool output\n")
    sys.exit(1)
fp = m.group(1).replace(":", "").strip().lower()
if not re.fullmatch(r"[0-9a-f]{64}", fp):
    sys.stderr.write(f"[init_keystore] ERROR: Unexpected SHA-256 format: {fp!r}\n")
    sys.exit(1)
print(fp)
')"

printf '%s\n' "${FP_HEX}" > "${ANCHOR_FILE}"
echo "[init_keystore] Wrote public SHA-256 anchor -> ${ANCHOR_FILE}"
echo "[init_keystore] Public cert SHA-256: ${FP_HEX}"
echo "[init_keystore] REMINDER: Back up ${KEYSTORE_PATH} and ${PASS_FILE} offline to encrypted storage."
