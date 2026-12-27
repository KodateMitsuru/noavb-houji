#!/usr/bin/env bash
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
KMI=${KMI:-android14-6.1}
DDK_ROOT=${DDK_ROOT:-/opt/ddk}
KDIR=${KDIR:-${DDK_ROOT}/kdir/${KMI}}
DDK_CLANG=${DDK_CLANG:-${DDK_ROOT}/clang/clang-r487747c}
STAGE="${ROOT}/build/kmi/${KMI}"
OUT="${ROOT}/build/ko/noavb_partition_redirect_${KMI}.ko"

test -f "${KDIR}/Makefile" || { echo "missing KDIR: ${KDIR}" >&2; exit 1; }
test -x "${DDK_CLANG}/bin/clang" || { echo "missing DDK clang: ${DDK_CLANG}/bin/clang" >&2; exit 1; }

mkdir -p "${STAGE}" "${ROOT}/build/ko"
find "${STAGE}" -maxdepth 1 -type l ! -exec test -e {} \; -delete
rm -f "${STAGE}/noavb_partition_redirect.c" "${STAGE}/.noavb_partition_redirect.o.cmd"
for f in "${ROOT}"/kernel/*; do
  ln -sfn "${f}" "${STAGE}/$(basename "${f}")"
done

export PATH="${DDK_CLANG}/bin:${PATH}"
make_vars=()
if [ "${NOAVB_SIM_OTA:-0}" = 1 ]; then
  make_vars+=(NOAVB_SIM_OTA=1)
fi
make -C "${KDIR}" ARCH=arm64 LLVM=1 CROSS_COMPILE=aarch64-linux-gnu- \
  "${make_vars[@]}" M="${STAGE}" -j"${JOBS:-$(nproc)}" modules
"${DDK_CLANG}/bin/llvm-strip" -d "${STAGE}/noavb_partition_redirect.ko"
cp -f "${STAGE}/noavb_partition_redirect.ko" "${OUT}"
LLVM_OBJCOPY="${DDK_CLANG}/bin/llvm-objcopy" python3 "${ROOT}/tools/patch_module_vermagic.py" "${OUT}"
echo "built ${OUT}"
