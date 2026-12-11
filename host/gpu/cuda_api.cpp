// SPDX-License-Identifier: MIT
#include "swag/gpu/cuda_api.h"

#include <dlfcn.h>

#include <mutex>

namespace swag::gpu {

const CudaApi* cuda_api(std::string* err) {
    static CudaApi api;
    static std::string load_err;
    static std::once_flag once;
    std::call_once(once, [] {
        api.lib = dlopen("libcuda.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!api.lib) {
            load_err = std::string("dlopen libcuda.so.1: ") + dlerror();
            return;
        }
#define SWAG_CU_LOAD(m, t, sym)                                     \
    api.m = reinterpret_cast<t*>(dlsym(api.lib, sym));              \
    if (!api.m) {                                                   \
        load_err = std::string("libcuda missing ") + sym;           \
        return;                                                     \
    }
        SWAG_CU_FNS(SWAG_CU_LOAD)
#undef SWAG_CU_LOAD
        CUresult r = api.cuInit(0);
        if (r != CUDA_SUCCESS) load_err = "cuInit failed: " + std::to_string(int(r));
    });
    if (!load_err.empty()) {
        if (err) *err = load_err;
        return nullptr;
    }
    return &api;
}

std::string cu_err(CUresult r) {
    const char* name = nullptr;
    const CudaApi* a = cuda_api(nullptr);
    if (a && a->cuGetErrorName(r, &name) == CUDA_SUCCESS && name) return name;
    return "CUresult " + std::to_string(int(r));
}

}  // namespace swag::gpu
