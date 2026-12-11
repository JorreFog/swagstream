package com.swagstream.client

import android.app.Application

class SwagApp : Application() {
    override fun onCreate() {
        super.onCreate()
        NativeBridge.load()
    }
}
