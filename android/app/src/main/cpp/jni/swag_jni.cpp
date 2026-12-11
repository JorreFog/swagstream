// JNI entry points for com.swagstream.client.NativeBridge (owner: android-app).
#include <jni.h>
#include <android/log.h>
#include <android/native_window_jni.h>

#define LOG_TAG "swagjni"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

extern "C" JNIEXPORT jstring JNICALL
Java_com_swagstream_client_NativeBridge_nativeBuildInfo(JNIEnv* env, jclass) {
    const char* info = "swagclient"
#ifdef SWAG_HAVE_COMMON
        " +common"
#endif
#ifdef SWAG_HAVE_VIDEO
        " +video"
#endif
        ;
    return env->NewStringUTF(info);
}
