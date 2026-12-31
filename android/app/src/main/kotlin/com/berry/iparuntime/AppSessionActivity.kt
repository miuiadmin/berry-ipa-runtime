package com.berry.iparuntime

import android.os.Bundle
import android.view.SurfaceHolder
import android.view.SurfaceView
import androidx.activity.ComponentActivity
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
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.FilledTonalButton
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.viewinterop.AndroidView
import com.berry.iparuntime.ui.BerryMaterialTheme

/** 全屏沉浸式 iOS 应用会话窗口：Edge-to-Edge SurfaceView + M3 Tonal 启动过渡层。 */
class AppSessionActivity : ComponentActivity() {
    companion object {
        const val EXTRA_SPACE_ID = "space_id"
        const val EXTRA_LABEL = "label"
        const val EXTRA_MACHO_PATH = "macho_path"
    }

    private var ready by mutableStateOf(false)

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        enableEdgeToEdge()

        val spaceId = intent.getStringExtra(EXTRA_SPACE_ID) ?: "default"
        val label = intent.getStringExtra(EXTRA_LABEL) ?: "iOS App"
        val dm = resources.displayMetrics
        if (BirNative.loaded) {
            BirNative.startDisplay(spaceId, dm.widthPixels, dm.heightPixels)
        }

        setContent {
            BerryMaterialTheme {
                Box(Modifier.fillMaxSize().background(MaterialTheme.colorScheme.surface)) {
                    AndroidView(
                        modifier = Modifier.fillMaxSize(),
                        factory = { ctx ->
                            SurfaceView(ctx).apply {
                                holder.addCallback(object : SurfaceHolder.Callback {
                                    override fun surfaceCreated(h: SurfaceHolder) {
                                        if (BirNative.loaded) BirNative.attachSurface(h.surface)
                                    }
                                    override fun surfaceChanged(h: SurfaceHolder, f: Int, w: Int, ht: Int) = Unit
                                    override fun surfaceDestroyed(h: SurfaceHolder) {
                                        if (BirNative.loaded) BirNative.attachSurface(null)
                                    }
                                })
                            }
                        },
                    )
                    AnimatedVisibility(visible = !ready, exit = fadeOut()) {
                        Column(
                            modifier = Modifier
                                .fillMaxSize()
                                .background(MaterialTheme.colorScheme.surfaceContainerLowest),
                            horizontalAlignment = Alignment.CenterHorizontally,
                            verticalArrangement = Arrangement.Center,
                        ) {
                            Text(
                                text = stringResource(R.string.starting_app, label),
                                style = MaterialTheme.typography.titleMedium,
                                fontWeight = FontWeight.SemiBold,
                            )
                            Spacer(Modifier.height(16.dp))
                            LinearProgressIndicator(
                                modifier = Modifier.width(180.dp),
                                strokeCap = StrokeCap.Round,
                            )
                            Spacer(Modifier.height(24.dp))
                            FilledTonalButton(
                                onClick = { finish() },
                                shape = RoundedCornerShape(18.dp),
                            ) {
                                Text(stringResource(R.string.back_to_space))
                            }
                        }
                    }
                }
            }
        }
    }

    override fun onDestroy() {
        if (BirNative.loaded) BirNative.attachSurface(null)
        super.onDestroy()
    }
}
