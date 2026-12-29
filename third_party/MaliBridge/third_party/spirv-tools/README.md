# SPIRV-Tools (linked statically into the Android server for the NMS encoder fix)

- What: SPIRV-Tools + SPIRV-Tools-opt v2022.4, the copy the Android NDK r27 ships at
  `<ndk>/sources/third_party/shaderc/third_party/spirv-tools` (no source of it is kept in this repository;
  `scripts/build-spvtools.sh` builds it from the NDK).
- Used by: `server/nmsenc_xform.cpp` (loop unrolling, scalar replacement, the disassembler/assembler/validator) for
  `server/server_nmsenc.c`.
- Licence: Apache License 2.0, Copyright (c) 2015-2022 The Khronos Group Inc. and the SPIRV-Tools contributors (full text in
  `LICENSE`, here). Binaries that contain the server built with it (libvkbridge_server.so, libvkbridge_jni.so) carry this notice
  in the app's licence list.
