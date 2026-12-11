# nv-codec-headers (vendored subset)

Source: https://github.com/FFmpeg/nv-codec-headers tag `n13.1.15.0` (commit 0a6fba9a2820628b8103464f4c8753ee05838baa),
corresponding to NVIDIA Video Codec SDK 13.1.15.

Files: `include/ffnvcodec/nvEncodeAPI.h` (NVIDIA, MIT licence in the file header) and
`include/ffnvcodec/dynlink_cuda.h` (MIT licence in the file header). Unmodified.
We load `libcuda.so.1` and `libnvidia-encode.so.1` at runtime (dlopen); nothing NVIDIA is linked at build time.
