package com.swagstream.client

import android.content.Intent
import android.os.Bundle
import android.view.KeyEvent
import android.view.MotionEvent
import androidx.activity.ComponentActivity
import androidx.activity.compose.BackHandler
import androidx.activity.compose.setContent
import androidx.activity.viewModels
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.runtime.DisposableEffect
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import com.swagstream.client.data.Host
import com.swagstream.client.stream.StreamActivity
import com.swagstream.client.ui.AddHostScreen
import com.swagstream.client.ui.HostsScreen
import com.swagstream.client.ui.IdleDim
import com.swagstream.client.ui.InputClock
import com.swagstream.client.ui.PairScreen
import com.swagstream.client.ui.SettingsScreen
import com.swagstream.client.ui.SwagTheme

class MainActivity : ComponentActivity() {
    private val model: AppModel by viewModels()

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContent {
            SwagTheme {
                Box(Modifier.fillMaxSize().background(Color.Black)) {
                    when (model.screen) {
                        Screen.HOSTS -> {
                            DisposableEffect(Unit) { model.startDiscovery(); onDispose { model.stopDiscovery() } }
                            HostsScreen(model, onStart = ::startStream)
                        }
                        Screen.ADD_HOST -> AddHostScreen(model)
                        Screen.PAIR -> PairScreen(model)
                        Screen.SETTINGS -> SettingsScreen(model)
                    }
                    if (model.screen != Screen.HOSTS) BackHandler { model.screen = Screen.HOSTS }
                    IdleDim()
                }
            }
        }
    }

    private fun startStream(h: Host) {
        startActivity(Intent(this, StreamActivity::class.java).apply {
            putExtra(StreamActivity.EXTRA_ADDRESS, h.address)
            putExtra(StreamActivity.EXTRA_PORT, h.port)
            putExtra(StreamActivity.EXTRA_NAME, h.name)
            putExtra(StreamActivity.EXTRA_PAIR_KEY, h.pairKey)
            putExtra(StreamActivity.EXTRA_HOST_ID, h.hostId)
        })
    }

    override fun dispatchKeyEvent(event: KeyEvent): Boolean { InputClock.bump(); return super.dispatchKeyEvent(event) }
    override fun dispatchTouchEvent(ev: MotionEvent): Boolean { InputClock.bump(); return super.dispatchTouchEvent(ev) }
    override fun dispatchGenericMotionEvent(ev: MotionEvent): Boolean { InputClock.bump(); return super.dispatchGenericMotionEvent(ev) }
}
