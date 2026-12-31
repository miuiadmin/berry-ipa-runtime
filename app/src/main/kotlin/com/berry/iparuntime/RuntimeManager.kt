package com.berry.iparuntime

import android.content.Context
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.net.Uri
import android.provider.OpenableColumns
import com.berry.iparuntime.shared.InstalledIpaRecord
import com.berry.iparuntime.shared.IpswBaseImporter
import com.berry.iparuntime.shared.SpaceStore
import java.io.File
import java.io.IOException

object RuntimeManager {
    @Volatile
    private var storeInst: SpaceStore? = null

    fun store(context: Context): SpaceStore =
        storeInst ?: synchronized(this) {
            storeInst ?: SpaceStore(context.applicationContext.filesDir).also {
                it.ensureDefaultSpace()
                storeInst = it
            }
        }

    fun importIpaFromUri(context: Context, spaceId: String, uri: Uri): InstalledIpaRecord {
        val tmp = File(context.cacheDir, "import-${System.currentTimeMillis()}.ipa")
        return try {
            (context.contentResolver.openInputStream(uri) ?: throw IOException("无法读取 IPA")).use { input ->
                tmp.outputStream().use { out -> input.copyTo(out, 65536) }
            }
            store(context).installIpa(spaceId, tmp)
        } finally {
            tmp.delete()
        }
    }

    fun importOptionalBaseFromUri(context: Context, spaceId: String, uri: Uri): Int {
        val tmp = File(context.cacheDir, "ios-base-${System.currentTimeMillis()}.zip")
        return try {
            (context.contentResolver.openInputStream(uri) ?: throw IOException("无法读取底座")).use { input ->
                tmp.outputStream().use { out -> input.copyTo(out, 65536) }
            }
            IpswBaseImporter.importOptionalBaseZip(store(context), spaceId, tmp)
        } finally {
            tmp.delete()
        }
    }

    fun launchIpa(context: Context, spaceId: String, app: InstalledIpaRecord): Process? {
        val bir = NativeBridge.runtimeExecutable(context)
        val st = store(context)
        val exe = st.executableFile(spaceId, app)
        if (!bir.isFile || !exe.isFile) return null
        val dataDir = File(st.spaceDir(spaceId), "root/var/mobile/Containers/Data/Application/${app.dataUuid}")
        return try {
            val pb = ProcessBuilder(bir.absolutePath, exe.absolutePath, "--space", spaceId, "--data", dataDir.absolutePath)
                .redirectErrorStream(true)
            pb.environment()["BIR_SPACE_ID"] = spaceId
            pb.environment()["BIR_DATA_DIR"] = dataDir.absolutePath
            pb.start()
        } catch (_: IOException) {
            null
        }
    }

    fun loadAppIcon(context: Context, spaceId: String, bundleId: String): Bitmap? {
        val f = File(store(context).spaceDir(spaceId), "apps/$bundleId/icon.png")
        return if (f.isFile) BitmapFactory.decodeFile(f.absolutePath) else null
    }

    fun queryDisplayName(context: Context, uri: Uri): String =
        runCatching {
            context.contentResolver.query(uri, arrayOf(OpenableColumns.DISPLAY_NAME), null, null, null)?.use { c ->
                if (c.moveToFirst()) c.getString(0) else null
            }
        }.getOrNull() ?: uri.lastPathSegment ?: "app.ipa"
}
