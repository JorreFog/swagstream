// Fence timestamps and JNI vendor-parameter query.
#include <errno.h>
#include <linux/sync_file.h>
#include <poll.h>
#include <string.h>
#include <sys/ioctl.h>

#include "swag_video.h"
#include "swv_internal.h"

namespace swv {

static JavaVM *g_vm = nullptr;

int64_t fence_signal_time(int fd) {
    if (fd < 0) return -1;
    struct sync_file_info info;
    memset(&info, 0, sizeof(info));
    if (ioctl(fd, SYNC_IOC_FILE_INFO, &info) < 0) return -1;
    if (info.num_fences == 0) return -1;
    std::vector<struct sync_fence_info> fences(info.num_fences);
    memset(fences.data(), 0, sizeof(struct sync_fence_info) * fences.size());
    info.sync_fence_info = (uint64_t)(uintptr_t)fences.data();
    if (ioctl(fd, SYNC_IOC_FILE_INFO, &info) < 0) return -1;
    if (info.status < 0) return -1;
    if (info.status == 0) return 0;  // not signalled
    int64_t t = 0;
    for (auto &f : fences) {
        if ((int64_t)f.timestamp_ns > t) t = (int64_t)f.timestamp_ns;  // last component to signal
    }
    return t;
}

int64_t fence_wait(int fd, int timeout_ms) {
    if (fd < 0) return -1;
    struct pollfd p = {fd, POLLIN, 0};
    int r;
    do {
        r = poll(&p, 1, timeout_ms);
    } while (r < 0 && errno == EINTR);
    return fence_signal_time(fd);
}

std::vector<std::string> query_vendor_params(const char *codec_name) {
    std::vector<std::string> out;
    if (!g_vm || !codec_name) return out;
    JNIEnv *env = nullptr;
    bool attached = false;
    if (g_vm->GetEnv((void **)&env, JNI_VERSION_1_6) != JNI_OK) {
        if (g_vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return out;
        attached = true;
    }
    jclass mc = env->FindClass("android/media/MediaCodec");
    jobject codec = nullptr;
    if (mc) {
        jmethodID create = env->GetStaticMethodID(mc, "createByCodecName", "(Ljava/lang/String;)Landroid/media/MediaCodec;");
        jstring jn = env->NewStringUTF(codec_name);
        codec = env->CallStaticObjectMethod(mc, create, jn);
        env->DeleteLocalRef(jn);
        if (env->ExceptionCheck()) { env->ExceptionClear(); codec = nullptr; }
    } else if (env->ExceptionCheck()) {
        env->ExceptionClear();
    }
    if (codec) {
        jmethodID gsvp = env->GetMethodID(mc, "getSupportedVendorParameters", "()Ljava/util/List;");
        jobject list = gsvp ? env->CallObjectMethod(codec, gsvp) : nullptr;
        if (env->ExceptionCheck()) { env->ExceptionClear(); list = nullptr; }
        if (list) {
            jclass lc = env->FindClass("java/util/List");
            jmethodID size = env->GetMethodID(lc, "size", "()I");
            jmethodID get = env->GetMethodID(lc, "get", "(I)Ljava/lang/Object;");
            jint n = env->CallIntMethod(list, size);
            for (jint i = 0; i < n; i++) {
                jstring s = (jstring)env->CallObjectMethod(list, get, i);
                if (!s) continue;
                const char *c = env->GetStringUTFChars(s, nullptr);
                if (c) { out.emplace_back(c); env->ReleaseStringUTFChars(s, c); }
                env->DeleteLocalRef(s);
            }
            env->DeleteLocalRef(lc);
            env->DeleteLocalRef(list);
        }
        jmethodID rel = env->GetMethodID(mc, "release", "()V");
        env->CallVoidMethod(codec, rel);
        if (env->ExceptionCheck()) env->ExceptionClear();
        env->DeleteLocalRef(codec);
    }
    if (mc) env->DeleteLocalRef(mc);
    if (attached) g_vm->DetachCurrentThread();
    return out;
}

}  // namespace swv

extern "C" void swv_global_init(JavaVM *vm) { swv::g_vm = vm; }
