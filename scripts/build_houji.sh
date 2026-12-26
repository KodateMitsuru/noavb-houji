#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_WIN="$(cd "${SCRIPT_DIR}/.." && pwd)"
WORK_DIR="${WORK_DIR:-$HOME/edkii_houji_work}"
MU_DIR="${WORK_DIR}/mu_aloha_platforms"
OUT_DIR="${REPO_WIN}/output"
CLEAN_BUILD="${CLEAN_BUILD:-1}"
MU_ALOHA_COMMIT="${MU_ALOHA_COMMIT:-14ef986c8dd29dd82ef3067a1ebaa9cdd02450c1}"
CLO_ABL_REPO="${CLO_ABL_REPO:-https://github.com/1vivy/edk2-gbl-chainload.git}"
CLO_ABL_FALLBACK_REPO="${CLO_ABL_FALLBACK_REPO:-https://github.com/Osilvfe/edk2-gbl-chainload.git}"
CLO_ABL_UPSTREAM_REPO="${CLO_ABL_UPSTREAM_REPO:-https://git.codelinaro.org/clo/la/abl/tianocore/edk2.git}"
CLO_ABL_TAG="${CLO_ABL_TAG:-KERNEL.PLATFORM.4.0.r1-15000-kernel.0}"
CLO_ABL_COMMIT="${CLO_ABL_COMMIT:-c63d5920b04d93c182adeb764d8befa796406ae6}"
CLO_DIR="${WORK_DIR}/clo_abl_edk2"

mkdir -p "${WORK_DIR}/.nuget/packages" "${WORK_DIR}/tmp" "${OUT_DIR}"
export TMPDIR="${TMPDIR:-${WORK_DIR}/tmp}"
export NUGET_PACKAGES="${WORK_DIR}/.nuget/packages"
export CLANG_BIN="${CLANG_BIN:-/usr/lib/llvm-14/bin/}"
export CLANGPDB_BIN="${CLANGPDB_BIN:-${CLANG_BIN}}"
export PATH="${CLANG_BIN%/}:${WORK_DIR}/bin:${PATH}"

for tool in clang lld-link llvm-objcopy; do
    if [ ! -x "${CLANG_BIN%/}/${tool}" ]; then
        echo "ERROR: Required LLVM tool missing or not executable: ${CLANG_BIN%/}/${tool}" >&2
        exit 1
    fi
done
echo "Using LLVM toolchain: $("${CLANG_BIN%/}/clang" --version | head -n 1)"

# Ensure venv is active
# shellcheck disable=SC1091
source "${WORK_DIR}/venv/bin/activate"

retry_cmd() {
    local attempt=1
    local max_attempts=3
    while true; do
        if "$@"; then
            return 0
        fi
        if [ "${attempt}" -ge "${max_attempts}" ]; then
            echo "ERROR: command failed after ${max_attempts} attempts: $*" >&2
            return 1
        fi
        echo "WARN: attempt ${attempt}/${max_attempts} failed; retrying in 10s..." >&2
        attempt=$((attempt + 1))
        sleep 10
    done
}

ACTUAL_MU_COMMIT="$(git -C "${MU_DIR}" rev-parse HEAD)"
if [ "${ACTUAL_MU_COMMIT}" != "${MU_ALOHA_COMMIT}" ]; then
    echo "ERROR: ${MU_DIR} HEAD (${ACTUAL_MU_COMMIT}) != pinned (${MU_ALOHA_COMMIT})" >&2
    exit 1
fi

fetch_clo_abl_commit() {
    local dst="$1"
    local url
    for url in "${CLO_ABL_REPO}" "${CLO_ABL_FALLBACK_REPO}" "${CLO_ABL_UPSTREAM_REPO}"; do
        [ -n "${url}" ] || continue
        echo "[0/6] Fetching CLO ABL baseline (${CLO_ABL_COMMIT}) from ${url}..."
        rm -rf "${dst}"
        mkdir -p "${dst}"
        git -C "${dst}" init -q
        if GIT_TERMINAL_PROMPT=0 GIT_HTTP_LOW_SPEED_LIMIT=1000 GIT_HTTP_LOW_SPEED_TIME=30 \
             git -C "${dst}" fetch --depth 1 "${url}" "${CLO_ABL_COMMIT}"; then
            git -C "${dst}" checkout --detach FETCH_HEAD
            return 0
        fi
        rm -rf "${dst}"
        if GIT_TERMINAL_PROMPT=0 GIT_HTTP_LOW_SPEED_LIMIT=1000 GIT_HTTP_LOW_SPEED_TIME=30 \
             git clone --depth 1 --branch "${CLO_ABL_TAG}" "${url}" "${dst}"; then
            return 0
        fi
        echo "WARN: failed to fetch CLO ABL baseline from ${url}" >&2
    done
    echo "ERROR: exhausted all mirrors for CLO ABL baseline (${CLO_ABL_COMMIT})" >&2
    return 1
}

if [ ! -d "${CLO_DIR}/QcomModulePkg" ] || \
   [ "$(git -C "${CLO_DIR}" rev-parse HEAD 2>/dev/null || true)" != "${CLO_ABL_COMMIT}" ]; then
    echo "[0/6] Provisioning CLO ABL baseline (${CLO_ABL_TAG}) into ${CLO_DIR}..."
    fetch_clo_abl_commit "${CLO_DIR}"
fi
ACTUAL_CLO_COMMIT="$(git -C "${CLO_DIR}" rev-parse HEAD)"
if [ "${ACTUAL_CLO_COMMIT}" != "${CLO_ABL_COMMIT}" ]; then
    echo "ERROR: ${CLO_DIR} HEAD (${ACTUAL_CLO_COMMIT}) != pinned (${CLO_ABL_COMMIT})" >&2
    exit 1
fi

cd "${MU_DIR}"

if [ ! -d "${WORK_DIR}/mu_libufdt" ]; then
    echo "[0/6] Caching mu_aloha_platforms LibUfdt..."
    git checkout HEAD -- Platforms/QcomModulePkg/Library/LibUfdt
    cp -a Platforms/QcomModulePkg/Library/LibUfdt "${WORK_DIR}/mu_libufdt"
fi

NEED_CLEAN=0
if [ "${CLEAN_BUILD}" -eq 1 ] || \
   [ ! -d "Silicon/QC/Sm8650/QcomPkg" ] || \
   [ ! -d "Platforms/HoujiPkg" ] || \
   [ ! -d "Build/HoujiPkg" ]; then
    NEED_CLEAN=1
fi

NEED_QCOM_SYNC=0
if [ "${NEED_CLEAN}" -eq 1 ] || \
   [ ! -f "Platforms/QcomModulePkg/.clo_tag" ] || \
   [ "$(cat Platforms/QcomModulePkg/.clo_tag)" != "${CLO_ABL_TAG}" ]; then
    NEED_QCOM_SYNC=1
fi

sync_qcom_clo_baseline() {
    echo "      Replacing Platforms/QcomModulePkg with CLO ${CLO_ABL_TAG} baseline..."
    rm -rf Platforms/QcomModulePkg
    mkdir -p Platforms/QcomModulePkg
    if command -v rsync >/dev/null 2>&1; then
        rsync -a \
            --exclude='Library/OpenDice' \
            --exclude='Library/aes' \
            --exclude='Library/lz4' \
            --exclude='Library/FastbootLib/FastbootSSL' \
            --exclude='Application/LinuxLoader/hibernation' \
            --exclude='build.config.*' \
            "${CLO_DIR}/QcomModulePkg/" Platforms/QcomModulePkg/
    else
        cp -a "${CLO_DIR}/QcomModulePkg/." Platforms/QcomModulePkg/
        rm -rf Platforms/QcomModulePkg/Library/OpenDice \
               Platforms/QcomModulePkg/Library/aes \
               Platforms/QcomModulePkg/Library/lz4 \
               Platforms/QcomModulePkg/Library/FastbootLib/FastbootSSL \
               Platforms/QcomModulePkg/Application/LinuxLoader/hibernation \
               Platforms/QcomModulePkg/build.config.*
    fi
    rm -rf Platforms/QcomModulePkg/Library/LibUfdt
    cp -a "${WORK_DIR}/mu_libufdt" Platforms/QcomModulePkg/Library/LibUfdt
    printf '%s\n' "${CLO_ABL_TAG}" > Platforms/QcomModulePkg/.clo_tag
}

XBLCORE_TE="${REPO_WIN}/src_overlay/Platforms/HoujiPkg/Device/xiaomi-houji/Binaries/RawFiles/XBLCore.te"
XBLCORE_SHA256="fb4aaf15c5c725ee6c003d68179f31688ba88dd9907577d7dce64f5051778d23"
if [ ! -f "${XBLCORE_TE}" ] || ! printf '%s  %s\n' "${XBLCORE_SHA256}" "${XBLCORE_TE}" | sha256sum -c - >/dev/null 2>&1; then
    echo "ERROR: XBLCore.te fingerprint mismatch (expected ${XBLCORE_SHA256})" >&2
    exit 1
fi

echo "[0.5/6] Embedding noavb_houji_ota LKM blob..."
LKM_KO="${REPO_WIN}/build/ko/noavb_houji_ota_android14-6.1.ko"
LKM_HDR_TMP="${WORK_DIR}/NoAvbLkmBlob.h.tmp"
LKM_HDR_DST="${REPO_WIN}/src_overlay/Platforms/QcomModulePkg/Library/BootLib/NoAvbLkmBlob.h"
if [ ! -f "${LKM_KO}" ] || [ "${REPO_WIN}/kernel/noavb_houji_ota.c" -nt "${LKM_KO}" ] || [ "${REPO_WIN}/kernel/Makefile" -nt "${LKM_KO}" ] || [ "${REPO_WIN}/tools/patch_module_vermagic.py" -nt "${LKM_KO}" ] || [ "${REPO_WIN}/scripts/build_kernel_module.sh" -nt "${LKM_KO}" ]; then
    bash "${REPO_WIN}/scripts/build_kernel_module.sh"
fi
python3 - "${LKM_KO}" "${LKM_HDR_TMP}" <<'EOF'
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
with open(hdr_path, "wb") as f:
    f.write("\n".join(lines).encode("ascii"))
EOF
if [ ! -f "${LKM_HDR_DST}" ] || ! cmp -s "${LKM_HDR_TMP}" "${LKM_HDR_DST}"; then
    cp -f "${LKM_HDR_TMP}" "${LKM_HDR_DST}"
    echo "      Updated NoAvbLkmBlob.h ($(wc -c < "${LKM_KO}") bytes)."
else
    echo "      NoAvbLkmBlob.h unchanged ($(wc -c < "${LKM_KO}") bytes)."
fi

if [ "${NEED_CLEAN}" -eq 1 ]; then
    echo "[1/6] Clean sync: Silicon/QC/Sm8650, HoujiPkg, QcomModulePkg (${CLO_ABL_TAG}), Build/HoujiPkg, and src_overlay..."
    rm -rf Silicon/QC/Sm8650/QcomPkg Platforms/HoujiPkg Build/HoujiPkg
    mkdir -p Silicon/QC/Sm8650
    cp -a Silicon/QC/Sm8850/QcomPkg Silicon/QC/Sm8650/QcomPkg
    sync_qcom_clo_baseline
    if command -v rsync >/dev/null 2>&1; then
        rsync -a --exclude=patches "${REPO_WIN}/src_overlay/." .
    else
        cp -a "${REPO_WIN}/src_overlay/." .
        rm -rf "${MU_DIR}/patches"
    fi
else
    echo "[1/6] Incremental sync: updating changed files from src_overlay (keeping Build/HoujiPkg)..."
    if [ "${NEED_QCOM_SYNC}" -eq 1 ]; then
        sync_qcom_clo_baseline
    fi
    if command -v rsync >/dev/null 2>&1; then
        rsync -a --exclude=patches "${REPO_WIN}/src_overlay/." .
    else
        cp -au "${REPO_WIN}/src_overlay/." .
        rm -rf "${MU_DIR}/patches"
    fi
fi

echo "[2/6] Applying QcomModulePkg patch series..."
QCOM_PATCH_DIR="${REPO_WIN}/src_overlay/patches"
QCOM_PATCH_STAMP="Platforms/QcomModulePkg/.houji_patch_sha256"
mapfile -t QCOM_PATCHES < <(find "${QCOM_PATCH_DIR}" -maxdepth 1 -name '0*.patch' | sort)
if [ "${#QCOM_PATCHES[@]}" -eq 0 ]; then
    echo "ERROR: No patches found in ${QCOM_PATCH_DIR}" >&2
    exit 1
fi
CUR_PATCH_SHA="$(sha256sum "${QCOM_PATCHES[@]}" | sha256sum | awk '{print $1}')"
APPLIED_PATCH_SHA="$(cat "${QCOM_PATCH_STAMP}" 2>/dev/null || true)"
if [ "${NEED_QCOM_SYNC}" -eq 1 ] || [ "${CUR_PATCH_SHA}" != "${APPLIED_PATCH_SHA}" ]; then
    if [ "${NEED_QCOM_SYNC}" -eq 0 ]; then
        sync_qcom_clo_baseline
        if command -v rsync >/dev/null 2>&1; then
            rsync -a --exclude=patches "${REPO_WIN}/src_overlay/Platforms/QcomModulePkg/." Platforms/QcomModulePkg/
        else
            cp -a "${REPO_WIN}/src_overlay/Platforms/QcomModulePkg/." Platforms/QcomModulePkg/
        fi
    fi
    for p in "${QCOM_PATCHES[@]}"; do
        echo "      Applying $(basename "${p}")"
        patch -d Platforms/QcomModulePkg -p1 -s --batch -i "${p}"
    done
    printf '%s\n' "${CUR_PATCH_SHA}" > "${QCOM_PATCH_STAMP}"
else
    echo "      Patch series already applied (${CUR_PATCH_SHA:0:12})"
fi

echo "[3/6] Initializing required submodules..."
SUBMODS=(
    "Binaries"
    "Common/MU_OEM_SAMPLE"
    "Common/MU"
    "Features/CONFIG"
    "Features/DFCI"
    "MU_BASECORE"
    "Platforms/OpensslPkg/Library/OpensslLib/openssl"
    "Platforms/MbedTlsPkg/Library/MbedTlsLib/mbedtls"
    "Platforms/CranePkg"
)
NEED_SETUP=0
for sm in "${SUBMODS[@]}"; do
    if [ ! -e "${sm}/.git" ]; then
        NEED_SETUP=1
        break
    fi
done

if [ "${NEED_SETUP}" -eq 1 ]; then
    if ! python3 Platforms/HoujiPkg/PlatformBuildNoSb.py --setup; then
        echo "stuart --setup returned non-zero; falling back to per-submodule init..."
        for sm in "${SUBMODS[@]}"; do
            if [ ! -e "${sm}/.git" ]; then
                git submodule update --init --depth 1 "${sm}" || git submodule update --init "${sm}"
            fi
        done
        # Recursive init for needed nested submodules
        git submodule update --init --recursive --depth 1 MU_BASECORE Common/MU Common/MU_OEM_SAMPLE Features/CONFIG Features/DFCI || \
            git submodule update --init --recursive MU_BASECORE Common/MU Common/MU_OEM_SAMPLE Features/CONFIG Features/DFCI
    fi
fi

echo "[4/6] Running stuart_update (if extdeps missing) and checking BaseTools..."
if [ ! -d "MU_BASECORE/BaseTools/Bin/Mu-Basetools_extdep" ] || [ "${FORCE_UPDATE:-0}" -eq 1 ]; then
    python3 Platforms/HoujiPkg/PlatformBuildNoSb.py --update
fi
if [ ! -x "MU_BASECORE/BaseTools/Source/C/bin/GenFv" ]; then
    make -C MU_BASECORE/BaseTools -j"$(nproc)"
fi

echo "[5/6] Building BootShim (UEFI_BASE=0xA2D00000, UEFI_SIZE=0x00400000)..."
# Always rebuild BootShim so UEFI_BASE/UEFI_SIZE changes cannot leave a stale
# relocation payload in incremental builds.
chmod +x build_boot_shim.sh
./build_boot_shim.sh -b 0xA2D00000 -s 0x00400000
ls -la BootShim/BootShim.bin

echo "[6/6] Building HoujiPkg NoSb for xiaomi-houji (V4 image only)..."
if [ "${NEED_CLEAN}" -eq 1 ]; then
    rm -rf Build/HoujiPkg
fi
python3 Platforms/HoujiPkg/PlatformBuildNoSb.py TARGET=DEBUG TARGET_DEVICE=xiaomi-houji

cp -f Build/HoujiPkg/DEBUG_CLANGPDB/FV/SM8650_EFI.fd "${OUT_DIR}/SM8650_EFI_HOUJI_NOSB.fd"

python3 PythonLibs/mkbootimg.py \
    --header_version 4 \
    --kernel Build/HoujiPkg/bootpayload.bin \
    -o Build/HoujiPkg/xiaomi-houji_v4.img \
    --pagesize 4096

cp -f Build/HoujiPkg/xiaomi-houji_v4.img "${OUT_DIR}/uefi_houji_nosb_v4.img"

echo "=== BUILD COMPLETE ==="
ls -lh "${OUT_DIR}"
