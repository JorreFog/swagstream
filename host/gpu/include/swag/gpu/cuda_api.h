// SPDX-License-Identifier: MIT
// CUDA driver API loaded at runtime from libcuda.so.1 (types from the vendored ffnvcodec dynlink_cuda.h).
#pragma once

#include <ffnvcodec/dynlink_cuda.h>

#include <string>

namespace swag::gpu {

struct CudaApi {
#define SWAG_CU_FNS(X) \
    X(cuInit, tcuInit, "cuInit") \
    X(cuDriverGetVersion, tcuDriverGetVersion, "cuDriverGetVersion") \
    X(cuDeviceGetCount, tcuDeviceGetCount, "cuDeviceGetCount") \
    X(cuDeviceGet, tcuDeviceGet, "cuDeviceGet") \
    X(cuDeviceGetName, tcuDeviceGetName, "cuDeviceGetName") \
    X(cuDeviceGetUuid, tcuDeviceGetUuid, "cuDeviceGetUuid") \
    X(cuCtxCreate, tcuCtxCreate_v2, "cuCtxCreate_v2") \
    X(cuCtxDestroy, tcuCtxDestroy_v2, "cuCtxDestroy_v2") \
    X(cuCtxPushCurrent, tcuCtxPushCurrent_v2, "cuCtxPushCurrent_v2") \
    X(cuCtxPopCurrent, tcuCtxPopCurrent_v2, "cuCtxPopCurrent_v2") \
    X(cuCtxGetStreamPriorityRange, tcuCtxGetStreamPriorityRange, "cuCtxGetStreamPriorityRange") \
    X(cuStreamCreateWithPriority, tcuStreamCreateWithPriority, "cuStreamCreateWithPriority") \
    X(cuStreamDestroy, tcuStreamDestroy_v2, "cuStreamDestroy_v2") \
    X(cuStreamSynchronize, tcuStreamSynchronize, "cuStreamSynchronize") \
    X(cuMemAlloc, tcuMemAlloc_v2, "cuMemAlloc_v2") \
    X(cuMemFree, tcuMemFree_v2, "cuMemFree_v2") \
    X(cuMemcpyDtoH, tcuMemcpyDtoH_v2, "cuMemcpyDtoH_v2") \
    X(cuMemcpy2D, tcuMemcpy2D_v2, "cuMemcpy2D_v2") \
    X(cuImportExternalMemory, tcuImportExternalMemory, "cuImportExternalMemory") \
    X(cuDestroyExternalMemory, tcuDestroyExternalMemory, "cuDestroyExternalMemory") \
    X(cuExternalMemoryGetMappedBuffer, tcuExternalMemoryGetMappedBuffer, "cuExternalMemoryGetMappedBuffer") \
    X(cuImportExternalSemaphore, tcuImportExternalSemaphore, "cuImportExternalSemaphore") \
    X(cuDestroyExternalSemaphore, tcuDestroyExternalSemaphore, "cuDestroyExternalSemaphore") \
    X(cuWaitExternalSemaphoresAsync, tcuWaitExternalSemaphoresAsync, "cuWaitExternalSemaphoresAsync") \
    X(cuSignalExternalSemaphoresAsync, tcuSignalExternalSemaphoresAsync, "cuSignalExternalSemaphoresAsync") \
    X(cuGetErrorName, tcuGetErrorName, "cuGetErrorName")
#define SWAG_CU_MEMBER(m, t, sym) t* m = nullptr;
    SWAG_CU_FNS(SWAG_CU_MEMBER)
#undef SWAG_CU_MEMBER
    void* lib = nullptr;
};

// Loads once; returns nullptr (and sets *err) if libcuda is missing.
const CudaApi* cuda_api(std::string* err);
std::string cu_err(CUresult r);

}  // namespace swag::gpu
