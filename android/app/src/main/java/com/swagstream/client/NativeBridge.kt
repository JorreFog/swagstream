package com.swagstream.client

/** All JNI entry points into libswagclient.so (cpp/jni/). */
object NativeBridge {
    @Volatile var loaded = false
        private set

    fun load() {
        if (!loaded) {
            System.loadLibrary("swagclient")
            loaded = true
        }
    }

    @JvmStatic external fun nativeBuildInfo(): String
}
