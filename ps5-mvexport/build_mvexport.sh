#!/bin/bash
set -euo pipefail
export PATH="/clang64/bin:/usr/bin:$PATH"

EXP="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="${PS5_MVFG_DIR:-$(dirname "$EXP")/ps5-mvfg}"
TC="$REPO/toolchain"
. "$TC/env.sh"

SCRATCH="${MVEXPORT_BUILD_DIR:-$(dirname "$EXP")/build}"
ELF="${MVEXPORT_BUILD_DIR:-$EXP}/ps5-mvexport.elf"
mkdir -p "$SCRATCH"
O="$(mktemp -d "$SCRATCH/mvexport-build.XXXXXXXX")"
mkdir "$O/driver"
printf 'Build workspace: %s\n' "$O"

echo "=== 1. Compile MV and native UI compute shaders ==="
for shader in mvexport mvexport_ui; do
  glslangValidator -V --target-env vulkan1.1 "$EXP/$shader.comp" -o "$O/$shader.spv"
  python3 - "$O/$shader.spv" "$O/${shader}_spv.h" "$shader" <<'PY'
import struct, sys
shader = sys.argv[3]
b = open(sys.argv[1], 'rb').read()
w = struct.unpack('<%dI' % (len(b) // 4), b)
with open(sys.argv[2], 'w') as f:
    f.write("#pragma once\n#include <stdint.h>\n")
    f.write(f"static const uint32_t g_{shader}_spv_words = {len(w)}u;\n")
    f.write(f"static const uint32_t g_{shader}_spv[] = {{\n")
    for i in range(0, len(w), 8):
        f.write("  " + ", ".join(f"0x{x:08x}" for x in w[i:i+8]) + ",\n")
    f.write("};\n")
print(f"{shader}_spv.h: {len(w)} words")
PY
done

CC="$NAT/tooling/prospero-clang18"
SDK="$PS5_PAYLOAD_SDK"
M3="$REPO/native/m3b3"
M2="$REPO/native/m2r"
M3B2="$REPO/native/m3b2"

CFLAGS="-std=c++20 -O2 -march=znver2 -msse4.1 -mavx2 -mno-vzeroupper -fno-exceptions -fPIC -fvisibility=hidden \
  -ffunction-sections -fdata-sections -DORBIS_VULKAN -isystem $VULKAN_INC -I$M3/vkloader -I$M3B2 -I$O -I$EXP"

echo "=== 2. Compile in-game pure-export module ==="
sh "$CC" -O2 -march=znver2 -msse4.1 -mavx2 -mno-vzeroupper -fPIC -fvisibility=hidden -c "$EXP/lz4.c" -o "$O/lz4.o"
sh "$CC" $CFLAGS -c "$EXP/mvexport_mod.cpp" -o "$O/mvexport_mod.o"
sh "$CC" $CFLAGS -c "$M3/heap.cpp" -o "$O/heap.o"
sh "$CC" $CFLAGS -c "$M3/emutls_simple.cpp" -o "$O/emutls_simple.o"
sh "$CC" $CFLAGS -c "$M3/vkloader/VKLoader.cpp" -o "$O/VKLoader.o"
sh "$CC" $CFLAGS -c "$M3/vkloader/vk_mem_alloc.cpp" -o "$O/vk_mem_alloc.o"
sh "$CC" $CFLAGS -c "$NAT/tooling/native/app_crt.cpp" -o "$O/app_crt.o"
sh "$CC" $CFLAGS -c "$NAT/tooling/native/app_cpp_runtime.cpp" -o "$O/app_cpp_runtime.o"

echo "=== 3. Link module against ps5vk prebuilt ==="
cp "$VK/lib/libps5vk.ps5.a" "$O/driver/libps5vk.ps5.a"
"$OBJCOPY" --redefine-sym vkGetInstanceProcAddr=ps5vk_driver_vkGetInstanceProcAddr "$O/driver/libps5vk.ps5.a"
cp "$VK/lib/libpsbc_driver.ps5.a" "$O/driver/libpsbc_driver.ps5.a"
for a in "$O/driver/libps5vk.ps5.a" "$O/driver/libpsbc_driver.ps5.a"; do
  "$OBJCOPY" --redefine-sym open=ps5fg_log_open --redefine-sym fopen=ps5fg_log_fopen "$a"
done

STUB_DIR="$SDK/target/lib"
STUBS=$(find "$STUB_DIR" -maxdepth 1 -name '*.so' ! -name 'libScePosixForWebKit.so' \
  ! -name 'libSceGLSlimVSH.so' ! -name 'libSceVideoOut.so' | sort)
# Keep the weak FlipStatus import even when the driver has no other VideoOut references.
"$LLD" -m elf_x86_64 -pie ${LLD_EXTRA:-} -z max-page-size=0x4000 -mllvm -emulated-tls --hash-style=gnu \
  -T "$NAT/tooling/native/ps5-pie.ld" -T "$HERE_ORBIS/orbis-shims/ehframe.ld" --eh-frame-hdr \
  --version-script "$M3/module.map" -e module_start --no-dynamic-linker \
  -o "$O/llvm-pie.elf" \
  "$O/emutls_simple.o" "$O/mvexport_mod.o" "$O/lz4.o" "$O/heap.o" "$O/VKLoader.o" "$O/vk_mem_alloc.o" \
  "$O/app_crt.o" "$O/app_cpp_runtime.o" \
  "$VK/lib/mesa-util/u_thread.o" "$VK/lib/mesa-util/anon_file.o" "$VK/lib/mesa-util/os_file.o" \
  --whole-archive \
  "$O/driver/libps5vk.ps5.a" "$VK/lib/libvk_runtime.ps5.a" \
  "$O/driver/libpsbc_driver.ps5.a" "$VK/lib/libpsbc_support.ps5.a" \
  --no-whole-archive \
  --no-as-needed "$STUB_DIR/libSceVideoOut.so" --as-needed $STUBS -L "$SDK/target/lib" \
  "$SDK/target/lib/libc++.a" "$SDK/target/lib/libc++abi.a" \
  "$SDK/target/lib/libunwind.a" "$SDK/target/lib/libc.a" -lpthread

"$TOOL" link --in "$O/llvm-pie.elf" --out "$O/vk.bin" \
  --stub-dir "$STUB_DIR" --module-sdk 0x02000009 --companion-sdk 0x08050001 --file-name "mvexport.prx"

echo "=== 4. Embed vk.bin and compile ps5-mvexport.elf ==="
(cd "$O" && "$LLD" -m elf_x86_64 -r -b binary -o vk_blob.o vk.bin)

SDK50="$TC/ps5-payload-sdk"
export LLVM_CONFIG=/clang64/bin/llvm-config
"$SDK50/bin/prospero-clang" -O2 -Wall -Wno-unused-function \
  -I"$M3B2" -I"$M2" -I"$REPO/native/one" -I"$REPO" \
  "$EXP/mvexport_loader.c" "$O/vk_blob.o" \
  -o "$ELF"

ls -lh "$O/vk.bin" "$ELF"
