package com.berry.iparuntime

import android.os.Bundle
import android.view.Choreographer
import android.view.MotionEvent
import android.view.SurfaceHolder
import android.view.SurfaceView
import androidx.activity.ComponentActivity
import androidx.activity.OnBackPressedCallback
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.compose.animation.AnimatedVisibility
import androidx.compose.animation.fadeOut
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.height
import androidx.compose.material3.Button
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.unit.dp
import androidx.compose.ui.viewinterop.AndroidView
import java.io.File

class AppSessionActivity : ComponentActivity(), Choreographer.FrameCallback {
    companion object {
        const val EXTRA_SPACE_ID = "space_id"
        const val EXTRA_BUNDLE_ID = "bundle_id"
        const val EXTRA_LABEL = "label"
    }

    private var firstFrame by mutableStateOf(false)
    private var proc: Process? = null
    private var vsyncRunning = false

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        enableEdgeToEdge()

        val spaceId = intent.getStringExtra(EXTRA_SPACE_ID) ?: "default"
        val bundleId = intent.getStringExtra(EXTRA_BUNDLE_ID) ?: return finish()
        val label = intent.getStringExtra(EXTRA_LABEL) ?: bundleId
        val app = RuntimeManager.store(this).listInstalledApps(spaceId).firstOrNull { it.bundleId == bundleId }
            ?: return finish()

        val root = File(RuntimeManager.store(this).spaceDir(spaceId), "root")
        val dm = resources.displayMetrics
        if (NativeBridge.loaded) {
            NativeBridge.nativeStartDisplayHost(spaceId, dm.widthPixels, dm.heightPixels, 60, dm.densityDpi)
            NativeBridge.nativeSetupInputPipes(root.absolutePath)
        }
        proc = RuntimeManager.launchIpa(this, spaceId, app)

        onBackPressedDispatcher.addCallback(
            this,
            object : OnBackPressedCallback(true) {
                override fun handleOnBackPressed() {
                    if (NativeBridge.loaded && firstFrame) {
                        NativeBridge.nativeSendKey(158, 1)
                        NativeBridge.nativeSendKey(158, 0)
                    } else {
                        finish()
                    }
                }
            },
        )

        setContent {
            BerryIpaTheme {
                Box(Modifier.fillMaxSize().background(Color(0xFF0B1026))) {
                    AndroidView(
                        modifier = Modifier.fillMaxSize(),
                        factory = { ctx ->
                            SurfaceView(ctx).apply {
                                holder.addCallback(
                                    object : SurfaceHolder.Callback {
                                        override fun surfaceCreated(h: SurfaceHolder) {
                                            if (NativeBridge.loaded) NativeBridge.nativeAttachSurface(h.surface)
                                            if (!vsyncRunning) {
                                                vsyncRunning = true
                                                Choreographer.getInstance().postFrameCallback(this@AppSessionActivity)
                                            }
                                        }
                                        override fun surfaceChanged(h: SurfaceHolder, f: Int, w: Int, ht: Int) = Unit
                                        override fun surfaceDestroyed(h: SurfaceHolder) {
                                            vsyncRunning = false
                                            if (NativeBridge.loaded) NativeBridge.nativeDetachSurface()
                                        }
                                    },
                                )
                                setOnTouchListener { _, ev ->
                                    if (NativeBridge.loaded) {
                                        val down = ev.actionMasked == MotionEvent.ACTION_DOWN || ev.actionMasked == MotionEvent.ACTION_MOVE
                                        NativeBridge.nativeSendTouch(ev.x.toInt(), ev.y.toInt(), if (down) 1 else 0)
                                    }
                                    true
                                }
                            }
                        },
                    )
                    AnimatedVisibility(visible = !firstFrame, exit = fadeOut()) {
                        Column(
                            Modifier.fillMaxSize().background(Color(0xFF0B1026)),
                            horizontalAlignment = Alignment.CenterHorizontally,
                            verticalArrangement = Arrangement.Center,
                        ) {
                            Text(stringResource(R.string.starting_app, label), style = MaterialTheme.typography.titleMedium, color = Color.White)
                            Spacer(Modifier.height(16.dp))
                            Button(onClick = { finish() }) { Text(stringResource(R.string.back_to_space)) }
                        }
                    }
                }
            }
        }
    }

    override fun doFrame(frameTimeNanos: Long) {
        if (!vsyncRunning) return
        if (NativeBridge.loaded) {
            if (!firstFrame && NativeBridge.nativePresentedFrames() > 0L) firstFrame = true
            if (firstFrame && !NativeBridge.nativeIsAppForeground()) {
                finish()
                return
            }
        }
        Choreographer.getInstance().postFrameCallback(this)
    }

    override fun onDestroy() {
        vsyncRunning = false
        proc?.destroy()
        proc = null
        if (NativeBridge.loaded) NativeBridge.nativeDetachSurface()
        super.onDestroy()
    }
}
