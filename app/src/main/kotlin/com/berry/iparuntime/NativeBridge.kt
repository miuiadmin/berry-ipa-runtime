package com.berry.iparuntime

import android.content.Context
import android.view.Surface
import java.io.File

object NativeBridge {
    val loaded: Boolean = runCatching {
        System.loadLibrary("bir_native")
        true
    }.getOrDefault(false)

    fun runtimeExecutable(context: Context): File =
        File(context.applicationInfo.nativeLibraryDir, "libbir_exec.so")

    @JvmStatic external fun nativeProtocolVersion(): Int
    @JvmStatic external fun nativeProbeGpuBackend(): String
    @JvmStatic external fun nativeStartDisplayHost(spaceId: String, width: Int, height: Int, refreshHz: Int, dpi: Int): Boolean
    @JvmStatic external fun nativeStopDisplayHost()
    @JvmStatic external fun nativeAttachSurface(surface: Surface)
    @JvmStatic external fun nativeDetachSurface()
    @JvmStatic external fun nativeSetupInputPipes(spaceRoot: String): Boolean
    @JvmStatic external fun nativeSendTouch(x: Int, y: Int, pressed: Int)
    @JvmStatic external fun nativeSendKey(keycode: Int, pressed: Int)
    @JvmStatic external fun nativePresentedFrames(): Long
    @JvmStatic external fun nativeIsAppForeground(): Boolean
}
