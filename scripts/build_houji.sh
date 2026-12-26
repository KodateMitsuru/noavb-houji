#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_WIN="$(cd "${SCRIPT_DIR}/.." && pwd)"
BUILD_DIR="${BUILD_DIR:-${REPO_WIN}/build}"
CLO_WORK="${CLO_WORK:-${BUILD_DIR}/clo_work/edk2}"
OUT_DIR="${OUT_DIR:-${REPO_WIN}/output}"
CLEAN_BUILD="${CLEAN_BUILD:-1}"
TARGET_DEVICE="${TARGET_DEVICE:-xiaomi-houji}"
TOOLCHAIN="CLANG35"
CLANG_BIN="${CLANG_BIN:-/usr/bin/}"

mkdir -p "${BUILD_DIR}" "${OUT_DIR}"
export PATH="${CLANG_BIN%/}:${PATH}"

for tool in clang llvm-ar llvm-objcopy make gcc python3 rsync; do
    if ! command -v "${tool}" >/dev/null 2>&1; then
        echo "ERROR: required tool missing: ${tool}" >&2
        exit 1
    fi
done

echo "Using LLVM toolchain: $("${CLANG_BIN%/}/clang" --version | head -n 1)"

XBLCORE_TE="${REPO_WIN}/src_overlay/Platforms/HoujiPkg/Device/xiaomi-houji/Binaries/RawFiles/XBLCore.te"
XBLCORE_SHA256="fb4aaf15c5c725ee6c003d68179f31688ba88dd9907577d7dce64f5051778d23"
if [ ! -f "${XBLCORE_TE}" ] || ! printf '%s  %s\n' "${XBLCORE_SHA256}" "${XBLCORE_TE}" | sha256sum -c - >/dev/null 2>&1; then
    echo "ERROR: XBLCore.te fingerprint mismatch (expected ${XBLCORE_SHA256})" >&2
    exit 1
fi

echo "[1/5] Building NoAVB OTA bridge LKM blob..."
LKM_KO="${REPO_WIN}/build/ko/noavb_houji_ota_android14-6.1.ko"
LKM_HDR_DST="${REPO_WIN}/src_overlay/Platforms/QcomModulePkg/Library/BootLib/NoAvbLkmBlob.h"
LKM_REBUILD=0
if [ ! -f "${LKM_KO}" ] || \
   [ "${REPO_WIN}/tools/patch_module_vermagic.py" -nt "${LKM_KO}" ] || \
   [ "${REPO_WIN}/scripts/build_kernel_module.sh" -nt "${LKM_KO}" ]; then
    LKM_REBUILD=1
else
    for kf in "${REPO_WIN}"/kernel/*; do
        if [ "${kf}" -nt "${LKM_KO}" ]; then
            LKM_REBUILD=1
            break
        fi
    done
fi
if [ "${LKM_REBUILD}" -eq 1 ]; then
    bash "${REPO_WIN}/scripts/build_kernel_module.sh"
fi
mkdir -p "${BUILD_DIR}" "$(dirname "${LKM_HDR_DST}")"
python3 - "${LKM_KO}" "${LKM_HDR_DST}" <<'PY'
import sys
ko_path, hdr_path = sys.argv[1], sys.argv[2]
data = open(ko_path, "rb").read()
lines = [
    "/* Auto-generated from build/ko/noavb_houji_ota_android14-6.1.ko - DO NOT EDIT BY HAND */",
    "#ifndef __NO_AVB_LKM_BLOB_H__",
    "#define __NO_AVB_LKM_BLOB_H__",
    "",
    f"STATIC CONST UINT8 mNoAvbLkmElf[{len(data)}] = {{",
]
for i in range(0, len(data), 12):
    chunk = ", ".join(f"0x{b:02X}" for b in data[i:i + 12])
    comma = "," if (i + 12) < len(data) else ""
    lines.append(f"  {chunk}{comma}")
lines.extend([
    "};",
    "",
    "#endif /* __NO_AVB_LKM_BLOB_H__ */",
    "",
])
open(hdr_path, "wb").write("\n".join(lines).encode("ascii"))
PY

echo "[2/5] Preparing repository-local CLO EDK2 work tree..."
if [ "${CLEAN_BUILD}" -eq 1 ] || [ ! -d "${CLO_WORK}/MdePkg" ]; then
    rm -rf "${CLO_WORK}"
    mkdir -p "${CLO_WORK}"
    rsync -a --exclude='.git' "${REPO_WIN}/edk2/" "${CLO_WORK}/"
fi
mkdir -p "${CLO_WORK}/Platforms" "${CLO_WORK}/Silicon/QC/Sm8650"
rsync -a "${REPO_WIN}/src_overlay/Platforms/HoujiPkg/" "${CLO_WORK}/Platforms/HoujiPkg/"
rsync -a "${REPO_WIN}/Silicon/QC/Sm8650/QcomPkg/" "${CLO_WORK}/Silicon/QC/Sm8650/QcomPkg/"

# QcomModulePkg must be pristine CLO baseline before overlay + patch series.
rm -rf "${CLO_WORK}/QcomModulePkg"
rsync -a --exclude='.git' "${REPO_WIN}/edk2/QcomModulePkg/" "${CLO_WORK}/QcomModulePkg/"
rsync -a "${REPO_WIN}/src_overlay/Platforms/QcomModulePkg/" "${CLO_WORK}/QcomModulePkg/"
for p in "${REPO_WIN}"/src_overlay/patches/0*.patch; do
    echo "      Applying $(basename "${p}")"
    patch -d "${CLO_WORK}/QcomModulePkg" -p1 -s --batch -i "${p}"
done

# Keep the two CLO core compatibility fixes in sync with the vendored tree.
cp -f "${REPO_WIN}/edk2/Conf/build_rule.txt" "${CLO_WORK}/Conf/build_rule.txt"
cp -f "${REPO_WIN}/edk2/MdePkg/Include/Library/BaseLib.h" "${CLO_WORK}/MdePkg/Include/Library/BaseLib.h"

echo "[3/5] Building repository-local BaseTools..."
if [ ! -x "${CLO_WORK}/BaseTools/Source/C/bin/GenFv" ]; then
    BUILD_CC='gcc -std=gnu11 -Wno-error' make -C "${CLO_WORK}/BaseTools" -j"$(nproc)" \
        EXTRA_OPTFLAGS='-std=gnu11 -Wno-error' > "${BUILD_DIR}/basetools.log" 2>&1 || {
        tail -n 80 "${BUILD_DIR}/basetools.log" >&2
        exit 1
    }
fi

echo "[4/5] Building BootShim (UEFI_BASE=0xA2D00000, UEFI_SIZE=0x00400000)..."
rm -f "${REPO_WIN}/BootShim/BootShim.elf" "${REPO_WIN}/BootShim/BootShim.bin"
chmod +x "${REPO_WIN}/scripts/build_boot_shim.sh"
bash "${REPO_WIN}/scripts/build_boot_shim.sh" -b 0xA2D00000 -s 0x00400000

echo "[5/5] Building CLO-only HoujiPkg Stage2..."
export WORKSPACE="${CLO_WORK}"
export PACKAGES_PATH="${CLO_WORK}:${CLO_WORK}/Platforms:${CLO_WORK}/Silicon/QC/Sm8650"
export EDK_TOOLS_PATH="${CLO_WORK}/BaseTools"
export PATH="${CLO_WORK}/BaseTools/BinWrappers/PosixLike:${CLANG_BIN%/}:${PATH}"
export CLANG_BIN
export CLANG35_BIN="${CLANG_BIN}"
export CLANG35_DLL=""
export CLANG_HOST_BIN="${CLANG_BIN}"

if [ "${CLEAN_BUILD}" -eq 1 ]; then
    rm -rf "${CLO_WORK}/Build/HoujiPkg"
fi
cd "${CLO_WORK}"
if ! build -p HoujiPkg/HoujiNoSb.dsc -a AARCH64 -t "${TOOLCHAIN}" -b DEBUG \
        -D TARGET_DEVICE="${TARGET_DEVICE}" > "${BUILD_DIR}/stage2_build.log" 2>&1; then
    tail -n 120 "${BUILD_DIR}/stage2_build.log" >&2
    exit 1
fi

FV="${CLO_WORK}/Build/HoujiPkg/DEBUG_${TOOLCHAIN}/FV/SM8650_EFI.fd"
if [ ! -f "${FV}" ]; then
    echo "ERROR: Stage2 FV not found: ${FV}" >&2
    exit 1
fi
cp -f "${FV}" "${OUT_DIR}/SM8650_EFI_HOUJI_NOSB.fd"

python3 - "${REPO_WIN}/BootShim/BootShim.bin" "${FV}" "${BUILD_DIR}/bootpayload.bin" <<'PY'
import gzip
import sys
bootshim_path, fd_path, out_path = sys.argv[1], sys.argv[2], sys.argv[3]
data = open(bootshim_path, "rb").read() + open(fd_path, "rb").read()
open(out_path, "wb").write(gzip.compress(data, 9))
PY

python3 "${REPO_WIN}/tools/mkbootimg.py" \
    --header_version 4 \
    --kernel "${BUILD_DIR}/bootpayload.bin" \
    -o "${OUT_DIR}/uefi_houji_nosb_v4.img" \
    --pagesize 4096

echo "=== BUILD COMPLETE ==="
ls -lh "${OUT_DIR}/SM8650_EFI_HOUJI_NOSB.fd" "${OUT_DIR}/uefi_houji_nosb_v4.img" "${BUILD_DIR}/bootpayload.bin"
