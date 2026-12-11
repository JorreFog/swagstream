// JNI entry points for com.swagstream.client.NativeBridge (owner: android-app).
#include <android/log.h>
#include <android/native_window_jni.h>
#include <jni.h>

#include <algorithm>
#include <cstring>
#include <string>

#include "pairing.h"
#include "session.h"

#ifdef SWAG_HAVE_VIDEO
#include "swag_video.h"
#endif

#define LOG_TAG "swagjni"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

using namespace swag::android;

namespace {
JavaVM* g_vm = nullptr;
jclass g_bridge = nullptr;
jmethodID g_on_rumble = nullptr;
}  // namespace

namespace swag::android {
// Host RUMBLE (latest wins) -> NativeBridge.onRumble on the calling (session) thread.
void jni_rumble(int pad, int low, int high, int duration_ms) {
    if (!g_vm || !g_on_rumble) return;
    JNIEnv* env = nullptr;
    bool attached = false;
    if (g_vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK) {
        if (g_vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return;
        attached = true;   // stays attached would be cheaper; detach to keep thread lifetimes simple
    }
    env->CallStaticVoidMethod(g_bridge, g_on_rumble, pad, low, high, duration_ms);
    if (env->ExceptionCheck()) env->ExceptionClear();
    if (attached) g_vm->DetachCurrentThread();
}
}  // namespace swag::android

namespace {
Session* S(jlong h) { return reinterpret_cast<Session*>(h); }

std::string jstr(JNIEnv* env, jstring s) {
    if (!s) return {};
    const char* c = env->GetStringUTFChars(s, nullptr);
    std::string r(c ? c : "");
    if (c) env->ReleaseStringUTFChars(s, c);
    return r;
}

std::vector<uint8_t> jbytes(JNIEnv* env, jbyteArray a) {
    std::vector<uint8_t> v;
    if (!a) return v;
    v.resize(env->GetArrayLength(a));
    if (!v.empty()) env->GetByteArrayRegion(a, 0, jsize(v.size()), reinterpret_cast<jbyte*>(v.data()));
    return v;
}
}  // namespace

extern "C" JNIEXPORT jint JNI_OnLoad(JavaVM* vm, void*) {
    g_vm = vm;
    JNIEnv* env = nullptr;
    if (vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) == JNI_OK) {
        if (jclass c = env->FindClass("com/swagstream/client/NativeBridge")) {
            g_bridge = static_cast<jclass>(env->NewGlobalRef(c));
            g_on_rumble = env->GetStaticMethodID(c, "onRumble", "(IIII)V");
        }
        if (env->ExceptionCheck()) env->ExceptionClear();
    }
#ifdef SWAG_HAVE_VIDEO
    swv_global_init(vm);
#else
    (void)vm;
#endif
    return JNI_VERSION_1_6;
}

#define FN(name) Java_com_swagstream_client_NativeBridge_##name

extern "C" {

JNIEXPORT jstring JNICALL FN(nativeBuildInfo)(JNIEnv* env, jclass) {
    const char* info = "swagclient"
#ifdef SWAG_HAVE_COMMON
                       " +common"
#endif
#ifdef SWAG_HAVE_VIDEO
                       " +video"
#endif
#ifdef SWAG_HAVE_OPUS
                       " +opus"
#endif
        ;
    return env->NewStringUTF(info);
}

JNIEXPORT jstring JNICALL FN(lastError)(JNIEnv* env, jclass) { return env->NewStringUTF(last_error().c_str()); }

// ---------------- pairing ----------------

JNIEXPORT jlong JNICALL FN(pairStart)(JNIEnv* env, jclass, jstring addr, jint port, jbyteArray cid, jstring name) {
    std::string err;
    auto id = jbytes(env, cid);
    if (id.size() != 16) { set_last_error("bad client id"); return 0; }
    Pairing* p = Pairing::start(jstr(env, addr), port, id.data(), jstr(env, name), &err);
    if (!p) set_last_error(err);
    return reinterpret_cast<jlong>(p);
}

JNIEXPORT jstring JNICALL FN(pairFinish)(JNIEnv* env, jclass, jlong h, jstring pin) {
    auto* p = reinterpret_cast<Pairing*>(h);
    if (!p) return env->NewStringUTF("err:no pairing in progress");
    std::string r = p->finish(jstr(env, pin));
    delete p;
    return env->NewStringUTF(r.c_str());
}

JNIEXPORT void JNICALL FN(pairCancel)(JNIEnv*, jclass, jlong h) { delete reinterpret_cast<Pairing*>(h); }

// ---------------- session ----------------

JNIEXPORT jlong JNICALL FN(sessionConnect)(JNIEnv* env, jclass, jstring addr, jint port, jbyteArray cid,
                                           jbyteArray hid, jbyteArray key, jintArray caps) {
    ConnectParams p;
    p.address = jstr(env, addr);
    p.port = port;
    auto c = jbytes(env, cid), h = jbytes(env, hid);
    if (c.size() == 16) std::memcpy(p.client_id, c.data(), 16);
    if (h.size() == 16) std::memcpy(p.host_id, h.data(), 16);
    p.pair_key = jbytes(env, key);
    jint cv[23]{};
    if (caps) env->GetIntArrayRegion(caps, 0, std::min<jsize>(23, env->GetArrayLength(caps)), cv);
    p.display_w = cv[0]; p.display_h = cv[1]; p.refresh_mhz = cv[2];
    p.want_w = cv[3]; p.want_h = cv[4]; p.want_fps_mhz = cv[5];
    p.codec = cv[6]; p.bit_depth = cv[7]; p.bitrate_kbps = cv[8]; p.hdr = cv[9];
    p.panel_max_nits = cv[10]; p.panel_min_millinits = cv[11]; p.audio_channels = cv[12];
    p.panel_avg_nits = cv[13];
    p.hdr_pref = cv[14];
    for (int i = 0; i < 8; ++i) p.panel_primaries[i] = cv[15 + i];
    std::string err;
    auto s = Session::connect(p, &err);
    if (!s) { set_last_error(err); return 0; }
    LOGI("session connected to %s:%d", p.address.c_str(), port);
    return reinterpret_cast<jlong>(s.release());
}

JNIEXPORT void JNICALL FN(sessionSetSurface)(JNIEnv* env, jclass, jlong h, jobject surface) {
    if (!h) return;
    ANativeWindow* w = surface ? ANativeWindow_fromSurface(env, surface) : nullptr;
    S(h)->set_surface(w);
    if (w) ANativeWindow_release(w);   // set_surface took its own reference
}

JNIEXPORT jboolean JNICALL FN(sessionStart)(JNIEnv*, jclass, jlong h) { return h && S(h)->start(); }

JNIEXPORT void JNICALL FN(sessionStop)(JNIEnv*, jclass, jlong h) {
    if (!h) return;
    S(h)->stop();
    delete S(h);
}

JNIEXPORT jstring JNICALL FN(sessionStatsLine)(JNIEnv* env, jclass, jlong h) {
    return env->NewStringUTF(h ? S(h)->stats_line().c_str() : "");
}

JNIEXPORT void JNICALL FN(sessionState)(JNIEnv* env, jclass, jlong h, jlongArray out) {
    if (!h || !out) return;
    jlong v[3] = {jlong(S(h)->state()), jlong(S(h)->ms_since_frame_change()), S(h)->hdr_active() ? 1 : 0};
    env->SetLongArrayRegion(out, 0, std::min<jsize>(3, env->GetArrayLength(out)), v);
}

JNIEXPORT jboolean JNICALL FN(sessionDumpCsv)(JNIEnv* env, jclass, jlong h, jstring dir) {
    return h && S(h)->dump_csv(jstr(env, dir));
}

JNIEXPORT void JNICALL FN(sessionRequestHdr)(JNIEnv*, jclass, jlong h, jboolean hdr) {
    if (h) S(h)->request_hdr(hdr);
}

JNIEXPORT void JNICALL FN(sessionSetDisplayVolume)(JNIEnv*, jclass, jlong h, jint mx, jint avg, jint mn_milli) {
    if (h) S(h)->set_display_volume(mx, avg, mn_milli);
}

// [hdr_window_brightness, sdr_white_pq_nits, peak_pq_nits, overlay_scale_srgb, overlay_scale_linear, model]
JNIEXPORT jfloatArray JNICALL FN(hdrDisplayTarget)(JNIEnv* env, jclass, jfloat slider) {
    swv_hdr_display_target t{};
    if (swv_hdr_display_target_for(slider, &t) < 0) return nullptr;
    float v[6] = {t.hdr_window_brightness, t.sdr_white_pq_nits, t.peak_pq_nits, t.overlay_scale_srgb,
                  t.overlay_scale_linear, float(t.model)};
    jfloatArray a = env->NewFloatArray(6);
    if (a) env->SetFloatArrayRegion(a, 0, 6, v);
    return a;
}

JNIEXPORT void JNICALL FN(sessionSetDisplayLuminance)(JNIEnv*, jclass, jlong h, jint white, jint peak, jfloat slider) {
    if (h) S(h)->set_display_luminance(white, peak, slider);
}

JNIEXPORT void JNICALL FN(sessionSetLink)(JNIEnv*, jclass, jlong h, jint rssi, jint mbps) {
    if (h) S(h)->set_link(rssi, mbps);
}

// ---------------- input ----------------

JNIEXPORT void JNICALL FN(sendGamepad)(JNIEnv*, jclass, jlong h, jint idx, jint type, jint buttons, jint lx, jint ly,
                                       jint rx, jint ry, jint lt, jint rt, jlong t) {
    if (!h) return;
    S(h)->gamepad(uint8_t(idx), uint8_t(type), uint32_t(buttons), int16_t(lx), int16_t(ly), int16_t(rx),
                          int16_t(ry), uint16_t(lt), uint16_t(rt), t);
}

JNIEXPORT void JNICALL FN(sendMouse)(JNIEnv*, jclass, jlong h, jint dx, jint dy, jint buttons, jint wv, jint wh,
                                     jboolean absValid, jint ax, jint ay, jlong t) {
    if (!h) return;
    S(h)->mouse(dx, dy, uint32_t(buttons), wv, wh, absValid, uint16_t(ax), uint16_t(ay), t);
}

JNIEXPORT void JNICALL FN(sendKeyboard)(JNIEnv*, jclass, jlong h, jint code, jboolean down, jlong t) {
    if (!h) return;
    S(h)->key(uint16_t(code), down, t);
}

JNIEXPORT void JNICALL FN(sendTouch)(JNIEnv* env, jclass, jlong h, jintArray contacts, jint count, jlong t) {
    if (!h) return;
    jint buf[40]{};
    if (count > 10) count = 10;
    if (count > 0) env->GetIntArrayRegion(contacts, 0, count * 4, buf);
    S(h)->touch(buf, count, t);
}

// ---------------- harness ----------------

JNIEXPORT jboolean JNICALL FN(harnessStart)(JNIEnv*, jclass, jlong h, jint period, jint count) {
    return h && S(h)->harness_start(period, count);
}

JNIEXPORT void JNICALL FN(harnessStop)(JNIEnv*, jclass, jlong h) {
    if (h) S(h)->harness_stop();
}

}  // extern "C"
