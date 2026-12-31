package com.berry.iparuntime

import android.app.Activity
import android.os.Bundle
import android.view.Surface
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.widget.LinearLayout
import android.widget.TextView

object BirNative {
    init { System.loadLibrary("bir_android") }
    @JvmStatic external fun version(): String
    @JvmStatic external fun startDisplay(spaceId: String, width: Int, height: Int): Boolean
    @JvmStatic external fun attachSurface(surface: Surface?)
    @JvmStatic external fun runMachO(path: String, spaceId: String, dataDir: String): Int
}

/** 极薄 Android 宿主壳：仅提供窗口与 Surface，所有 iOS Wine 解析与运行逻辑全部在 C++20 core/ 中实现。 */
class MainActivity : Activity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        val dm = resources.displayMetrics
        BirNative.startDisplay("default", dm.widthPixels, dm.heightPixels)

        val root = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        val status = TextView(this).apply {
            text = "Berry IPA Runtime (iOS Wine) · ${BirNative.version()}"
            setPadding(36, 48, 36, 24)
        }
        val surfaceView = SurfaceView(this).apply {
            holder.addCallback(object : SurfaceHolder.Callback {
                override fun surfaceCreated(h: SurfaceHolder) = BirNative.attachSurface(h.surface)
                override fun surfaceChanged(h: SurfaceHolder, f: Int, w: Int, ht: Int) = Unit
                override fun surfaceDestroyed(h: SurfaceHolder) = BirNative.attachSurface(null)
            })
        }
        root.addView(status)
        root.addView(surfaceView, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, 0, 1f))
        setContentView(root)
    }
}
