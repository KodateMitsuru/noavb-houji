#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"

STOCK_BOOT="${STOCK_BOOT:-${ROOT}/build/ota_4.0.2_raw/boot.img}"
STOCK_ABL="${STOCK_ABL:-${ROOT}/build/ota_4.0.2_raw/abl_stock_402.img}"
RELEASE_DIR="${RELEASE_DIR:-${ROOT}/output/release_4.0.2_noavb}"
OUT_IMG="${OUT_IMG:-${RELEASE_DIR}/images/boot_noavb.img}"
BUILD_TARGET="${BUILD_TARGET:-RELEASE}"
CLEAN_BUILD="${CLEAN_BUILD:-1}"
CLANG_BIN="${CLANG_BIN:-/usr/bin/}"

for req in "${STOCK_BOOT}" "${STOCK_ABL}"; do
    if [ ! -f "${req}" ]; then
        echo "ERROR: missing required stock image: ${req}" >&2
        exit 1
    fi
done

CLANG_BIN="${CLANG_BIN}" CLEAN_BUILD="${CLEAN_BUILD}" BUILD_TARGET="${BUILD_TARGET}" \
    bash "${ROOT}/scripts/build_houji.sh"

mkdir -p "$(dirname "${OUT_IMG}")"
python3 "${ROOT}/tools/pack_noavb_boot.py" \
    --stage2 "${ROOT}/output/uefi_houji_nosb_v4.img" \
    --stock-boot "${STOCK_BOOT}" \
    --stock-abl "${STOCK_ABL}" \
    --out "${OUT_IMG}"

python3 - "${RELEASE_DIR}" "${OUT_IMG}" <<'PY'
import hashlib, pathlib, sys
rel = pathlib.Path(sys.argv[1])
img = pathlib.Path(sys.argv[2])
sha = hashlib.sha256(img.read_bytes()).hexdigest()
try:
    rel_name = str(img.relative_to(rel))
except ValueError:
    rel_name = img.name
sums = rel / "SHA256SUMS"
lines = sums.read_text().splitlines() if sums.exists() else []
new_lines = []
found = False
for line in lines:
    if line.endswith(f"  {rel_name}") or line.endswith(f" {rel_name}"):
        new_lines.append(f"{sha}  {rel_name}")
        found = True
    else:
        new_lines.append(line)
if not found:
    new_lines.append(f"{sha}  {rel_name}")
sums.write_text("\n".join(new_lines) + "\n")
print(f"Updated {sums}: {sha}  {rel_name}")
PY
