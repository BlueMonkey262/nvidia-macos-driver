#!/bin/bash
# build_nvrmvolta.sh <src> <ogkm580> <img> <out>: the Volta build of NVRM.kext (macOS 15 and 26, x86_64). It is kexts/NVRM on top of
# NVIDIA's closed core of Linux branch 580 instead of the open one of branch 620: see kexts/NVRMVolta/mkimage.py and nvv_loader.cpp.
#   <src>      the kexts directory of this tree
#   <ogkm580>  open-gpu-kernel-modules at the tag of the .run file the core came from (580.196.11): only its headers are used
#   <img>      mkimage.py's output directory (nvv_tables.S, nvv_imports.inc)
#   <out>      a new directory; an existing one is moved aside to <out>.before
# The core itself is not in the kext: core.img goes to /Library/NullMoth/volta/, root:wheel 0644.
set -uo pipefail
SRC=$(cd "${1:?kexts directory}" && pwd); OGKM=$(cd "${2:?open-gpu-kernel-modules 580 tree}" && pwd); IMG=$(cd "${3:?mkimage.py output}" && pwd); OUT=${4:?output directory}
[ ! -e "$OUT" ] || mv "$OUT" "$OUT.before.$(date +%s)"; mkdir -p "$OUT/NVRM.kext/Contents/MacOS"; OUT=$(cd "$OUT" && pwd)
python3 - "$OGKM" <<'PY' || exit 3
import os, sys
def edit(rel, old, new):
    p = os.path.join(sys.argv[1], rel); s = open(p).read()
    if new in s: return
    assert s.count(old) == 1, f"{rel}: anchor found {s.count(old)} times"
    open(p, "w").write(s.replace(old, new))
edit("src/common/sdk/nvidia/inc/cpuopsys.h", "defined(__INTEGRITY) ) && !defined(nvmacosx)", "defined(__INTEGRITY) || defined(NV_DARWIN) ) && !defined(nvmacosx)")
for rel in ("src/common/inc/nvVer.h", "src/common/inc/nvUnixVersion.h"):
    edit(rel, "defined(NV_QNX) || defined(NV_INTEGRITY) || \\", "defined(NV_QNX) || defined(NV_INTEGRITY) || defined(NV_DARWIN) || \\")
PY
CXX_SOURCES=( NVRM/NVRM.cpp NVRM/nv_xnu_power.cpp NVRM/nv_xnu_stubs.cpp NVRM/nvrm_fbinfo.cpp NVRM/nvrm_gpuva.cpp NVRM/nvrm_power.cpp
              NVRM/nvrm_surfshare.cpp NVRM/os-xnu.cpp NVRM/os-xnu2.cpp NVRM/nv_rtd3.cpp NVRM/nvrm_ddc.cpp
              NVRMVolta/nvv_loader.cpp NVRMVolta/nvv_port580.cpp NVRMVolta/nvv_kernside.cpp )
SDK=$(xcrun --show-sdk-path); KHDR="$SDK/System/Library/Frameworks/Kernel.framework/Headers"; NV="$OGKM/src/nvidia"
INC=( -I"$KHDR" -I"$SRC/NVRM" -I"$SRC/NVRMVolta" -I"$IMG"
  -I"$NV/arch/nvalloc/unix/include" -I"$NV/arch/nvalloc/common/inc" -I"$NV/arch/nvalloc/common/inc/gsp"
  -I"$OGKM/src/common/sdk/nvidia/inc" -I"$OGKM/src/common/sdk/nvidia/inc/hw" -I"$OGKM/src/common/inc" -I"$OGKM/src/common/shared/inc"
  -I"$NV/inc" -I"$NV/inc/os" -I"$NV/inc/kernel" -I"$NV/kernel/inc" -I"$NV/interface" -I"$OGKM/src/common/nvlink/interface"
  -I"$OGKM/src/common/inc/swref" -I"$OGKM/src/common/inc/swref/published" -I"$NV/inc/libraries" -I"$NV/src/libraries" -I"$NV/generated"
  -I"$NV/src/mm/uvm/interface" )
RMDEFS=( -DNV_X86_64 -DNV_ARCH_BITS=64 -DLOCK_VAL_ENABLED=0 -DPORT_ATOMIC_64_BIT_SUPPORTED=1 -DPORT_IS_KERNEL_BUILD=1 -DPORT_IS_CHECKED_BUILD=0
  -DPORT_MODULE_atomic=1 -DPORT_MODULE_core=1 -DPORT_MODULE_cpu=1 -DPORT_MODULE_crypto=1 -DPORT_MODULE_debug=1 -DPORT_MODULE_memory=1
  -DPORT_MODULE_safe=1 -DPORT_MODULE_string=1 -DPORT_MODULE_sync=1 -DPORT_MODULE_thread=1 -DPORT_MODULE_util=1 -DPORT_MODULE_example=0
  -DPORT_MODULE_mmio=0 -DPORT_MODULE_time=0 -DRS_STANDALONE=0 -DRS_STANDALONE_TEST=0 -DRS_COMPATABILITY_MODE=1 -DRS_PROVIDES_API_STATE=0
  -DNV_CONTAINERS_NO_TEMPLATES -DNV_DARWIN -D__NO_CTYPE )
CFLAGS=( -arch x86_64 -fapple-kext -mkernel -nostdinc "${INC[@]}" -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT "${RMDEFS[@]}" -DNVV_CORE580
  -mmacosx-version-min=15.0 -g0 -ffile-prefix-map="$SRC"=driver -ffile-prefix-map="$OGKM"=nvidia -ffile-prefix-map="$HOME"=/build
  -std=c++17 -fno-rtti -fno-exceptions -fno-builtin -fno-common -Wall -Wno-unused-parameter -Wno-inconsistent-missing-override -Wno-unused-function -O2 )
OBJS=(); pids=()
for s in "${CXX_SOURCES[@]}"; do
  o="$OUT/$(basename "${s%.cpp}").o"; OBJS+=("$o")
  xcrun clang++ "${CFLAGS[@]}" -c "$SRC/$s" -o "$o" 2>"$o.err" & pids+=($!)
done
bad=0; i=0
for p in "${pids[@]}"; do wait "$p" || { bad=1; echo "STOP: ${CXX_SOURCES[$i]} did not compile"; grep -A3 "error:" "$OUT/$(basename "${CXX_SOURCES[$i]%.cpp}").o.err" | head -${ERRS:-24}; }; i=$((i+1)); done
[ $bad = 0 ] || exit 1
xcrun clang -arch x86_64 -mkernel -mmacosx-version-min=15.0 -c "$IMG/nvv_tables.S" -o "$OUT/nvv_tables.o" || exit 1
xcrun clang++ -arch x86_64 -mmacosx-version-min=15.0 -fapple-kext -nostdlib -Xlinker -kext -lkmodc++ -lkmod -lcc_kext "${OBJS[@]}" "$OUT/nvv_tables.o" \
  -o "$OUT/NVRM.kext/Contents/MacOS/NVRM" 2>"$OUT/link.err" || { echo "STOP: link failed"; grep -v "built for newer" "$OUT/link.err" | head -40; exit 1; }
cp "$SRC/NVRM/Info.plist" "$OUT/NVRM.kext/Contents/Info.plist"
# a card without outputs (PCI class 3D controller) gets no screen: see NVRMNoScreen
K=":IOKitPersonalities:NVRMNoScreen"; PL="$OUT/NVRM.kext/Contents/Info.plist"
for e in "$K dict" "$K:CFBundleIdentifier string com.nullmoth.NVRM" "$K:IOClass string NVRMNoScreen" "$K:IOMatchCategory string IOFramebuffer" \
  "$K:IOPCIClassMatch string 0x03020000&0xffff0000" "$K:IOPCIPrimaryMatch string 0x000010de&0x0000ffff" "$K:IOProbeScore integer 60000" \
  "$K:IOProviderClass string IOPCIDevice"; do /usr/libexec/PlistBuddy -c "Add $e" "$PL" || exit 1; done; plutil -lint -s "$PL" || exit 1
xcrun nm -u "$OUT/NVRM.kext/Contents/MacOS/NVRM" > "$OUT/imports.txt"; xcrun nm "$OUT/NVRM.kext/Contents/MacOS/NVRM" > "$OUT/symbols.txt"
xcrun strip -S "$OUT/NVRM.kext/Contents/MacOS/NVRM"
echo "NVRM (Volta) $(shasum -a 256 "$OUT/NVRM.kext/Contents/MacOS/NVRM" | cut -c1-16) $(stat -f %z "$OUT/NVRM.kext/Contents/MacOS/NVRM") B, $(cat "$OUT"/*.o.err | grep -c ': warning:') warnings"
