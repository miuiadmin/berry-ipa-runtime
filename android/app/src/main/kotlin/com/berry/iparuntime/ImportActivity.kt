package com.berry.iparuntime

import android.content.Context
import android.content.Intent
import android.graphics.BitmapFactory
import android.net.Uri
import android.os.Bundle
import android.provider.OpenableColumns
import android.text.format.Formatter
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.compose.animation.core.animateFloatAsState
import androidx.compose.animation.core.tween
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.rounded.ArrowBack
import androidx.compose.material.icons.rounded.CheckCircle
import androidx.compose.material.icons.rounded.Error
import androidx.compose.material.icons.rounded.FolderZip
import androidx.compose.material.icons.rounded.LockOpen
import androidx.compose.material.icons.rounded.PlayArrow
import androidx.compose.material.icons.rounded.RadioButtonUnchecked
import androidx.compose.material.icons.rounded.Refresh
import androidx.compose.material3.Button
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.FilledTonalButton
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LargeTopAppBar
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TopAppBarDefaults
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.input.nestedscroll.nestedScroll
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.berry.iparuntime.ui.AppLocaleHelper
import com.berry.iparuntime.ui.BerryMaterialTheme
import java.io.File
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger

private enum class ImportPhase { COPYING, INSTALLING, SUCCESS, ERROR }

private enum class ImportStepStatus { WAITING, RUNNING, DONE, FAILED }

private data class ImportedAppInfo(
    val bundleId: String,
    val label: String,
    val version: String,
    val minIos: String,
    val arch: String,
    val machoPath: String,
    val iconPath: String,
)

private data class ImportProgressSample(
    val percent: Int,
    val stage: Int,
    val stageCount: Int,
    val detail: String,
)

private data class ImportUiState(
    val phase: ImportPhase = ImportPhase.COPYING,
    val percent: Int = 0,
    val stage: Int = 0,
    val stageCount: Int = ImportActivity.STEP_COUNT,
    val detail: String = "",
    val stepStates: List<ImportStepStatus> = List(ImportActivity.STEP_COUNT) { ImportStepStatus.WAITING },
    val fileName: String = "app.ipa",
    val fileSizeBytes: Long = 0L,
    val result: ImportedAppInfo? = null,
    val errorCode: String = "",
    val errorDetail: String = "",
)

/**
 * 全屏 Material Design 3 Expressive IPA 导入与解析进度页：
 * - 展示安装包信息、6 步解析清单、实时进度条与百分比；
 * - 成功时展示应用图标 / 元数据 / 脱壳徽章并可直接启动会话；
 * - 失败时给出本地化病因、错误代码与原始诊断信息，可重试或返回；
 * - 所有 .ipa 解析与安装逻辑均在 C++20 `core/`（BirNative）中完成，本页仅驱动状态 UI。
 */
class ImportActivity : ComponentActivity() {
    companion object {
        const val EXTRA_SPACE_ID = "space_id"
        const val EXTRA_IPA_URI = "ipa_uri"
        const val EXTRA_IPA_PATH = "ipa_path"
        const val EXTRA_DISPLAY_NAME = "display_name"
        const val STEP_COUNT = 6
    }

    private val io = Executors.newSingleThreadExecutor()
    private var ui by mutableStateOf(ImportUiState())

    @Volatile private var runSeq = 0
    @Volatile private var destroyed = false

    override fun attachBaseContext(newBase: Context) {
        super.attachBaseContext(AppLocaleHelper.wrapContext(newBase))
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        enableEdgeToEdge()
        startImport()

        setContent {
            BerryMaterialTheme {
                ImportScreen(
                    state = ui,
                    onBack = { finish() },
                    onRetry = { startImport() },
                    onFinish = {
                        setResult(RESULT_OK)
                        finish()
                    },
                    onLaunch = { info -> launchApp(info) },
                )
            }
        }
    }

    private fun spaceIdFromIntent(): String =
        intent.getStringExtra(EXTRA_SPACE_ID)?.takeIf { it.isNotBlank() } ?: "default"

    private fun launchApp(info: ImportedAppInfo) {
        setResult(RESULT_OK)
        startActivity(
            Intent(this, AppSessionActivity::class.java).apply {
                putExtra(AppSessionActivity.EXTRA_SPACE_ID, spaceIdFromIntent())
                putExtra(AppSessionActivity.EXTRA_LABEL, info.label)
                putExtra(AppSessionActivity.EXTRA_MACHO_PATH, info.machoPath)
            },
        )
        finish()
    }

    private fun startImport() {
        val seq = ++runSeq
        val spaceId = spaceIdFromIntent()
        val ipaPathExtra = intent.getStringExtra(EXTRA_IPA_PATH)?.takeIf { it.isNotBlank() }
        val ipaUriStr = intent.getStringExtra(EXTRA_IPA_URI)?.takeIf { it.isNotBlank() }
        val displayNameExtra = intent.getStringExtra(EXTRA_DISPLAY_NAME)?.takeIf { it.isNotBlank() }

        Diagnostics.log(
            "import",
            "startImport: space=" + spaceId +
                ", name=" + (displayNameExtra ?: "app.ipa") +
                ", hasUri=" + (ipaUriStr != null) +
                ", hasPath=" + (ipaPathExtra != null),
        )

        if (ipaPathExtra == null && ipaUriStr == null) {
            Diagnostics.log("import", "startImport failed: missing ipa source (READ_FAILED)")
            ui = ImportUiState(
                phase = ImportPhase.ERROR,
                fileName = displayNameExtra ?: "app.ipa",
                errorCode = "READ_FAILED",
                errorDetail = getString(R.string.import_error_read),
                stepStates = stepStatesForStage(0, failed = true),
            )
            return
        }

        ui = ImportUiState(
            phase = ImportPhase.COPYING,
            fileName = displayNameExtra ?: "app.ipa",
            stepStates = stepStatesForStage(0),
        )
        io.execute { runImport(seq, spaceId, ipaPathExtra, ipaUriStr, displayNameExtra) }
    }

    private fun runImport(
        seq: Int,
        spaceId: String,
        ipaPathExtra: String?,
        ipaUriStr: String?,
        displayNameExtra: String?,
    ) {
        var localPath: String = ""
        var localName: String = displayNameExtra ?: "app.ipa"
        var isCachedCopy = false

        try {
            if (ipaPathExtra != null) {
                val f = File(ipaPathExtra)
                if (!f.isFile) {
                    Diagnostics.log("import", "failed: code=READ_FAILED stage=0 detail=path not a file: " + ipaPathExtra)
                    updateUi(seq) {
                        it.copy(
                            phase = ImportPhase.ERROR,
                            errorCode = "READ_FAILED",
                            errorDetail = getString(R.string.import_error_read),
                            stepStates = stepStatesForStage(0, failed = true),
                        )
                    }
                    return
                }
                localPath = f.absolutePath
                localName = displayNameExtra ?: f.name
                val size = f.length()
                updateUi(seq) {
                    it.copy(
                        phase = ImportPhase.INSTALLING,
                        fileName = localName,
                        fileSizeBytes = size,
                        percent = 0,
                        stage = 0,
                        stepStates = stepStatesForStage(0),
                    )
                }
            } else {
                if (ipaUriStr == null) {
                    Diagnostics.log("import", "failed: code=READ_FAILED stage=0 detail=missing uri and path")
                    updateUi(seq) {
                        it.copy(
                            phase = ImportPhase.ERROR,
                            errorCode = "READ_FAILED",
                            errorDetail = getString(R.string.import_error_read),
                            stepStates = stepStatesForStage(0, failed = true),
                        )
                    }
                    return
                }
                val uri = Uri.parse(ipaUriStr)
                if (displayNameExtra == null) {
                    localName = queryDisplayName(uri) ?: localName
                }
                val declaredSize = querySize(uri)
                val importsDir = File(cacheDir, "imports").apply { mkdirs() }
                val dst = File(importsDir, "import-${System.currentTimeMillis()}.ipa")
                val input = contentResolver.openInputStream(uri)
                    ?: throw IllegalStateException("empty input stream")
                var copied = 0L
                var lastPost = 0L
                input.use { inp ->
                    dst.outputStream().use { out ->
                        val buf = ByteArray(64 * 1024)
                        while (true) {
                            if (destroyed || seq != runSeq) {
                                dst.delete()
                                return
                            }
                            val n = inp.read(buf)
                            if (n < 0) break
                            out.write(buf, 0, n)
                            copied += n
                            val now = System.currentTimeMillis()
                            if (now - lastPost >= 70) {
                                lastPost = now
                                val copyPct = if (declaredSize > 0) {
                                    ((copied * 100) / declaredSize).toInt().coerceIn(0, 100)
                                } else 0
                                updateUi(seq) {
                                    it.copy(
                                        phase = ImportPhase.COPYING,
                                        fileName = localName,
                                        fileSizeBytes = if (declaredSize > 0) declaredSize else copied,
                                        percent = copyPct * 8 / 100,
                                        stage = 0,
                                        stepStates = stepStatesForStage(0),
                                    )
                                }
                            }
                        }
                    }
                }
                localPath = dst.absolutePath
                isCachedCopy = true
                val size = dst.length()
                updateUi(seq) {
                    it.copy(
                        phase = ImportPhase.INSTALLING,
                        fileName = localName,
                        fileSizeBytes = size,
                        percent = 8,
                        stage = 0,
                        stepStates = stepStatesForStage(0),
                    )
                }
            }
        } catch (t: Throwable) {
            if (destroyed || seq != runSeq) return
            Diagnostics.log(
                "import",
                "copy failed: " + t.javaClass.name + ": " + (t.message ?: "") + " (name=" + localName + ")",
            )
            updateUi(seq) {
                it.copy(
                    phase = ImportPhase.ERROR,
                    errorCode = "READ_FAILED",
                    errorDetail = getString(
                        R.string.import_copy_failed,
                        t.message ?: t.javaClass.simpleName,
                    ),
                    stepStates = stepStatesForStage(0, failed = true),
                )
            }
            return
        }

        // 后台轮询 BirNative.installProgress()（约 80ms 一次），实时刷新 Compose 状态
        val lastStage = AtomicInteger(0)
        val installDone = AtomicBoolean(false)
        val poller = Thread {
            try {
                Thread.sleep(80)
            } catch (e: InterruptedException) {
                return@Thread
            }
            while (!installDone.get() && !destroyed && seq == runSeq) {
                val raw = if (BirNative.loaded) {
                    runCatching { BirNative.installProgress() }.getOrNull()
                } else null
                if (!raw.isNullOrBlank()) {
                    parseProgress(raw)?.let { sample ->
                        val stage = sample.stage.coerceIn(0, STEP_COUNT - 1)
                        lastStage.set(stage)
                        updateUi(seq) { st ->
                            st.copy(
                                phase = ImportPhase.INSTALLING,
                                percent = sample.percent.coerceIn(0, 100),
                                stage = stage,
                                stageCount = if (sample.stageCount > 0) sample.stageCount else STEP_COUNT,
                                detail = sample.detail,
                                stepStates = stepStatesForStage(stage),
                            )
                        }
                    }
                }
                try {
                    Thread.sleep(80)
                } catch (e: InterruptedException) {
                    break
                }
            }
        }
        poller.isDaemon = true
        poller.name = "import-progress-poll"
        poller.start()

        val rawResult: String = try {
            if (BirNative.loaded) {
                BirNative.installIpaTracked(filesDir.absolutePath, spaceId, localPath)
            } else {
                "ERR|UNKNOWN|native library unavailable"
            }
        } catch (t: Throwable) {
            "ERR|UNKNOWN|${t.message ?: t.javaClass.simpleName}"
        } finally {
            installDone.set(true)
            poller.interrupt()
        }

        if (isCachedCopy) {
            runCatching { File(localPath).delete() }
        }
        if (destroyed || seq != runSeq) return

        if (rawResult.startsWith("OK|")) {
            val p = rawResult.split('|', limit = 8)
            val info = ImportedAppInfo(
                bundleId = p.getOrElse(1) { "" },
                label = p.getOrElse(2) { "" }.ifBlank { localName.removeSuffix(".ipa") },
                version = p.getOrElse(3) { "" }.ifBlank { "-" },
                minIos = p.getOrElse(4) { "" }.ifBlank { "-" },
                arch = p.getOrElse(5) { "" }.ifBlank { "arm64" },
                machoPath = p.getOrElse(6) { "" },
                iconPath = p.getOrElse(7) { "" },
            )
            Diagnostics.log(
                "import",
                "success: bundle=" + info.bundleId +
                    ", label=" + info.label +
                    ", version=" + info.version +
                    ", minIos=" + info.minIos +
                    ", arch=" + info.arch,
            )
            runOnUiThread {
                if (!destroyed && seq == runSeq && !isFinishing) setResult(RESULT_OK)
            }
            updateUi(seq) {
                it.copy(
                    phase = ImportPhase.SUCCESS,
                    percent = 100,
                    stage = STEP_COUNT - 1,
                    stageCount = STEP_COUNT,
                    detail = "",
                    stepStates = List(STEP_COUNT) { ImportStepStatus.DONE },
                    result = info,
                    errorCode = "",
                    errorDetail = "",
                )
            }
        } else {
            var code = "UNKNOWN"
            var detail = rawResult
            if (rawResult.startsWith("ERR|")) {
                val parts = rawResult.removePrefix("ERR|").split('|', limit = 2)
                code = parts.getOrElse(0) { "" }.trim().takeIf { it.isNotBlank() } ?: "UNKNOWN"
                detail = parts.getOrElse(1) { "" }
            }
            val finalStageSnap = if (BirNative.loaded) {
                runCatching { BirNative.installProgress() }.getOrNull()
            } else null
            val snapStage = finalStageSnap?.let { parseProgress(it)?.stage }
            val failStage = (snapStage ?: errorCodeToStage(code) ?: lastStage.get())
                .coerceIn(0, STEP_COUNT - 1)
            Diagnostics.log(
                "import",
                "failed: code=" + code + ", stage=" + failStage + ", detail=" + detail,
            )
            updateUi(seq) {
                it.copy(
                    phase = ImportPhase.ERROR,
                    stage = failStage,
                    errorCode = code,
                    errorDetail = detail,
                    stepStates = stepStatesForStage(failStage, failed = true),
                )
            }
        }
    }

    private fun updateUi(seq: Int, transform: (ImportUiState) -> ImportUiState) {
        runOnUiThread {
            if (!destroyed && seq == runSeq) {
                ui = transform(ui)
            }
        }
    }

    private fun stepStatesForStage(stage: Int, failed: Boolean = false): List<ImportStepStatus> =
        List(STEP_COUNT) { i ->
            when {
                i < stage -> ImportStepStatus.DONE
                i == stage -> if (failed) ImportStepStatus.FAILED else ImportStepStatus.RUNNING
                else -> ImportStepStatus.WAITING
            }
        }

    private fun parseProgress(raw: String): ImportProgressSample? {
        if (raw.isBlank()) return null
        val parts = raw.split('|', limit = 4)
        if (parts.size < 2) return null
        val percent = parts[0].trim().toFloatOrNull()?.toInt() ?: return null
        val stage = parts[1].trim().toIntOrNull() ?: return null
        val count = parts.getOrNull(2)?.trim()?.toIntOrNull() ?: STEP_COUNT
        val detail = parts.getOrNull(3)?.trim() ?: ""
        return ImportProgressSample(percent, stage, count, detail)
    }

    private fun queryDisplayName(uri: Uri): String? = runCatching {
        contentResolver.query(uri, arrayOf(OpenableColumns.DISPLAY_NAME), null, null, null)?.use { c ->
            if (c.moveToFirst()) {
                val idx = c.getColumnIndex(OpenableColumns.DISPLAY_NAME)
                if (idx >= 0) c.getString(idx) else null
            } else null
        }
    }.getOrNull()?.takeIf { it.isNotBlank() }

    private fun querySize(uri: Uri): Long = runCatching {
        contentResolver.query(uri, arrayOf(OpenableColumns.SIZE), null, null, null)?.use { c ->
            if (c.moveToFirst()) {
                val idx = c.getColumnIndex(OpenableColumns.SIZE)
                if (idx >= 0 && !c.isNull(idx)) c.getLong(idx) else null
            } else null
        }
    }.getOrNull() ?: -1L

    override fun onDestroy() {
        destroyed = true
        runSeq += 1
        io.shutdownNow()
        super.onDestroy()
    }
}

@OptIn(ExperimentalMaterial3Api::class)
@Composable
private fun ImportScreen(
    state: ImportUiState,
    onBack: () -> Unit,
    onRetry: () -> Unit,
    onFinish: () -> Unit,
    onLaunch: (ImportedAppInfo) -> Unit,
) {
    val scrollBehavior = TopAppBarDefaults.exitUntilCollapsedScrollBehavior()
    val stepTitles = listOf(
        stringResource(R.string.import_step_read),
        stringResource(R.string.import_step_zip),
        stringResource(R.string.import_step_plist),
        stringResource(R.string.import_step_macho),
        stringResource(R.string.import_step_extract),
        stringResource(R.string.import_step_icon),
    )
    val stageCount = if (state.stageCount > 0) state.stageCount else ImportActivity.STEP_COUNT
    val currentStage = state.stage.coerceIn(0, stepTitles.lastIndex)
    val animatedProgress by animateFloatAsState(
        targetValue = state.percent.coerceIn(0, 100) / 100f,
        animationSpec = tween(durationMillis = 220),
        label = "importProgress",
    )

    Scaffold(
        modifier = Modifier
            .fillMaxSize()
            .nestedScroll(scrollBehavior.nestedScrollConnection),
        containerColor = MaterialTheme.colorScheme.surface,
        topBar = {
            LargeTopAppBar(
                title = {
                    Text(
                        text = stringResource(R.string.import_title),
                        fontWeight = FontWeight.SemiBold,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                },
                navigationIcon = {
                    IconButton(onClick = onBack) {
                        Icon(
                            imageVector = Icons.AutoMirrored.Rounded.ArrowBack,
                            contentDescription = stringResource(R.string.import_back),
                        )
                    }
                },
                scrollBehavior = scrollBehavior,
                colors = TopAppBarDefaults.largeTopAppBarColors(
                    containerColor = MaterialTheme.colorScheme.surface,
                    scrolledContainerColor = MaterialTheme.colorScheme.surfaceContainer,
                ),
            )
        },
    ) { innerPadding ->
        Column(
            modifier = Modifier
                .fillMaxSize()
                .padding(innerPadding)
                .verticalScroll(rememberScrollState())
                .padding(horizontal = 16.dp)
                .padding(bottom = 28.dp),
            verticalArrangement = Arrangement.spacedBy(14.dp),
        ) {
            FileInfoCard(fileName = state.fileName, fileSizeBytes = state.fileSizeBytes)
            ProgressCard(
                state = state,
                stage = currentStage,
                stageCount = stageCount,
                stepTitles = stepTitles,
                animatedProgress = animatedProgress,
            )
            StepsChecklistCard(stepTitles = stepTitles, statuses = state.stepStates)

            when (state.phase) {
                ImportPhase.SUCCESS -> state.result?.let { info ->
                    SuccessSection(info = info, onLaunch = onLaunch, onFinish = onFinish)
                }
                ImportPhase.ERROR -> ErrorSection(
                    errorCode = state.errorCode,
                    errorDetail = state.errorDetail,
                    onRetry = onRetry,
                    onBack = onBack,
                )
                else -> Unit
            }
        }
    }
}

@Composable
private fun FileInfoCard(fileName: String, fileSizeBytes: Long) {
    val context = LocalContext.current
    Card(
        shape = RoundedCornerShape(24.dp),
        colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainerLow),
        modifier = Modifier.fillMaxWidth(),
    ) {
        Row(
            modifier = Modifier.padding(horizontal = 18.dp, vertical = 16.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Box(
                contentAlignment = Alignment.Center,
                modifier = Modifier
                    .size(44.dp)
                    .clip(RoundedCornerShape(14.dp))
                    .background(MaterialTheme.colorScheme.primaryContainer),
            ) {
                Icon(
                    imageVector = Icons.Rounded.FolderZip,
                    contentDescription = null,
                    tint = MaterialTheme.colorScheme.onPrimaryContainer,
                    modifier = Modifier.size(24.dp),
                )
            }
            Spacer(Modifier.width(14.dp))
            Column(Modifier.weight(1f)) {
                Text(
                    text = stringResource(R.string.import_file_label),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                Text(
                    text = fileName,
                    style = MaterialTheme.typography.titleMedium,
                    fontWeight = FontWeight.SemiBold,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
                if (fileSizeBytes > 0L) {
                    Text(
                        text = Formatter.formatShortFileSize(context, fileSizeBytes),
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                }
            }
        }
    }
}

@Composable
private fun ProgressCard(
    state: ImportUiState,
    stage: Int,
    stageCount: Int,
    stepTitles: List<String>,
    animatedProgress: Float,
) {
    Card(
        shape = RoundedCornerShape(24.dp),
        colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainerLow),
        modifier = Modifier.fillMaxWidth(),
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(18.dp),
            verticalArrangement = Arrangement.spacedBy(12.dp),
        ) {
            Row(verticalAlignment = Alignment.CenterVertically) {
                Text(
                    text = when (state.phase) {
                        ImportPhase.SUCCESS -> stringResource(R.string.import_status_done)
                        ImportPhase.ERROR -> stringResource(R.string.import_status_failed)
                        else -> stringResource(
                            R.string.import_step_progress,
                            stage + 1,
                            stageCount,
                            stepTitles[stage],
                        )
                    },
                    style = MaterialTheme.typography.titleMedium,
                    fontWeight = FontWeight.SemiBold,
                    color = if (state.phase == ImportPhase.ERROR) {
                        MaterialTheme.colorScheme.error
                    } else {
                        MaterialTheme.colorScheme.onSurface
                    },
                    modifier = Modifier.weight(1f),
                    maxLines = 2,
                    overflow = TextOverflow.Ellipsis,
                )
                Spacer(Modifier.width(12.dp))
                Text(
                    text = stringResource(R.string.import_percent, state.percent.coerceIn(0, 100)),
                    style = MaterialTheme.typography.labelLarge,
                    fontWeight = FontWeight.SemiBold,
                    color = if (state.phase == ImportPhase.ERROR) {
                        MaterialTheme.colorScheme.error
                    } else {
                        MaterialTheme.colorScheme.primary
                    },
                )
            }
            LinearProgressIndicator(
                progress = { animatedProgress },
                modifier = Modifier
                    .fillMaxWidth()
                    .height(6.dp),
                color = if (state.phase == ImportPhase.ERROR) {
                    MaterialTheme.colorScheme.error
                } else {
                    MaterialTheme.colorScheme.primary
                },
                trackColor = MaterialTheme.colorScheme.surfaceContainerHighest,
                strokeCap = StrokeCap.Round,
            )
            if (state.detail.isNotBlank() && state.phase == ImportPhase.INSTALLING) {
                Text(
                    text = state.detail,
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    maxLines = 2,
                    overflow = TextOverflow.Ellipsis,
                )
            }
        }
    }
}

@Composable
private fun StepsChecklistCard(stepTitles: List<String>, statuses: List<ImportStepStatus>) {
    Card(
        shape = RoundedCornerShape(24.dp),
        colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainerLow),
        modifier = Modifier.fillMaxWidth(),
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(vertical = 6.dp),
        ) {
            stepTitles.forEachIndexed { index, title ->
                val status = statuses.getOrElse(index) { ImportStepStatus.WAITING }
                StepRow(title = title, status = status)
                if (index != stepTitles.lastIndex) {
                    HorizontalDivider(
                        modifier = Modifier.padding(horizontal = 18.dp),
                        color = MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.4f),
                    )
                }
            }
        }
    }
}

@Composable
private fun StepRow(title: String, status: ImportStepStatus) {
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .padding(horizontal = 18.dp, vertical = 12.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Box(modifier = Modifier.size(24.dp), contentAlignment = Alignment.Center) {
            when (status) {
                ImportStepStatus.WAITING -> Icon(
                    imageVector = Icons.Rounded.RadioButtonUnchecked,
                    contentDescription = null,
                    tint = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.size(20.dp),
                )
                ImportStepStatus.RUNNING -> CircularProgressIndicator(
                    modifier = Modifier.size(18.dp),
                    strokeWidth = 2.dp,
                    color = MaterialTheme.colorScheme.primary,
                )
                ImportStepStatus.DONE -> Icon(
                    imageVector = Icons.Rounded.CheckCircle,
                    contentDescription = null,
                    tint = MaterialTheme.colorScheme.primary,
                    modifier = Modifier.size(22.dp),
                )
                ImportStepStatus.FAILED -> Icon(
                    imageVector = Icons.Rounded.Error,
                    contentDescription = null,
                    tint = MaterialTheme.colorScheme.error,
                    modifier = Modifier.size(22.dp),
                )
            }
        }
        Spacer(Modifier.width(14.dp))
        Text(
            text = title,
            style = MaterialTheme.typography.bodyLarge,
            fontWeight = if (status == ImportStepStatus.RUNNING || status == ImportStepStatus.DONE) {
                FontWeight.SemiBold
            } else {
                FontWeight.Normal
            },
            color = when (status) {
                ImportStepStatus.WAITING -> MaterialTheme.colorScheme.onSurfaceVariant
                ImportStepStatus.FAILED -> MaterialTheme.colorScheme.error
                else -> MaterialTheme.colorScheme.onSurface
            },
            modifier = Modifier.weight(1f),
        )
        Spacer(Modifier.width(8.dp))
        Text(
            text = stringResource(
                when (status) {
                    ImportStepStatus.WAITING -> R.string.import_step_waiting
                    ImportStepStatus.RUNNING -> R.string.import_step_running
                    ImportStepStatus.DONE -> R.string.import_step_done
                    ImportStepStatus.FAILED -> R.string.import_step_failed
                },
            ),
            style = MaterialTheme.typography.labelMedium,
            color = when (status) {
                ImportStepStatus.FAILED -> MaterialTheme.colorScheme.error
                ImportStepStatus.RUNNING, ImportStepStatus.DONE -> MaterialTheme.colorScheme.primary
                else -> MaterialTheme.colorScheme.onSurfaceVariant
            },
        )
    }
}

@Composable
private fun SuccessSection(
    info: ImportedAppInfo,
    onLaunch: (ImportedAppInfo) -> Unit,
    onFinish: () -> Unit,
) {
    val iconBitmap = remember(info.iconPath) {
        if (info.iconPath.isNotBlank() && File(info.iconPath).isFile) {
            runCatching { BitmapFactory.decodeFile(info.iconPath)?.asImageBitmap() }.getOrNull()
        } else null
    }

    Column(
        modifier = Modifier.fillMaxWidth(),
        verticalArrangement = Arrangement.spacedBy(14.dp),
    ) {
        Card(
            shape = RoundedCornerShape(24.dp),
            colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainerLow),
            modifier = Modifier.fillMaxWidth(),
        ) {
            Column(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(18.dp),
                verticalArrangement = Arrangement.spacedBy(12.dp),
            ) {
                Row(verticalAlignment = Alignment.CenterVertically) {
                    Surface(
                        shape = RoundedCornerShape(20.dp),
                        color = MaterialTheme.colorScheme.primaryContainer,
                        modifier = Modifier.size(64.dp),
                    ) {
                        if (iconBitmap != null) {
                            Image(
                                bitmap = iconBitmap,
                                contentDescription = info.label,
                                modifier = Modifier.fillMaxSize(),
                            )
                        } else {
                            Box(contentAlignment = Alignment.Center) {
                                Text(
                                    text = info.label.take(1).uppercase(),
                                    style = MaterialTheme.typography.headlineSmall,
                                    fontWeight = FontWeight.Bold,
                                    color = MaterialTheme.colorScheme.onPrimaryContainer,
                                )
                            }
                        }
                    }
                    Spacer(Modifier.width(14.dp))
                    Column(
                        modifier = Modifier.weight(1f),
                        verticalArrangement = Arrangement.spacedBy(6.dp),
                    ) {
                        Text(
                            text = info.label,
                            style = MaterialTheme.typography.titleLarge,
                            fontWeight = FontWeight.SemiBold,
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                        )
                        Surface(
                            shape = CircleShape,
                            color = MaterialTheme.colorScheme.tertiaryContainer,
                            contentColor = MaterialTheme.colorScheme.onTertiaryContainer,
                        ) {
                            Row(
                                modifier = Modifier.padding(horizontal = 10.dp, vertical = 5.dp),
                                verticalAlignment = Alignment.CenterVertically,
                            ) {
                                Icon(
                                    imageVector = Icons.Rounded.LockOpen,
                                    contentDescription = null,
                                    modifier = Modifier.size(14.dp),
                                )
                                Spacer(Modifier.width(6.dp))
                                Text(
                                    text = stringResource(R.string.import_success_badge_decrypted),
                                    style = MaterialTheme.typography.labelMedium,
                                )
                            }
                        }
                    }
                }
                HorizontalDivider(color = MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.4f))
                MetaRow(stringResource(R.string.import_meta_bundle), info.bundleId)
                MetaRow(stringResource(R.string.import_meta_version), info.version)
                MetaRow(stringResource(R.string.import_meta_min_ios), info.minIos)
                MetaRow(stringResource(R.string.import_meta_arch), info.arch)
            }
        }
        Button(
            onClick = { onLaunch(info) },
            shape = RoundedCornerShape(18.dp),
            modifier = Modifier
                .fillMaxWidth()
                .height(52.dp),
        ) {
            Icon(Icons.Rounded.PlayArrow, contentDescription = null)
            Spacer(Modifier.width(8.dp))
            Text(stringResource(R.string.import_launch), fontWeight = FontWeight.Medium)
        }
        FilledTonalButton(
            onClick = onFinish,
            shape = RoundedCornerShape(18.dp),
            modifier = Modifier
                .fillMaxWidth()
                .height(52.dp),
        ) {
            Text(stringResource(R.string.import_finish), fontWeight = FontWeight.Medium)
        }
    }
}

@Composable
private fun MetaRow(label: String, value: String) {
    Row(
        modifier = Modifier.fillMaxWidth(),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Text(
            text = label,
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
            modifier = Modifier.width(92.dp),
        )
        Text(
            text = value,
            style = MaterialTheme.typography.bodyMedium,
            fontWeight = FontWeight.Medium,
            modifier = Modifier.weight(1f),
            maxLines = 1,
            overflow = TextOverflow.Ellipsis,
        )
    }
}

@Composable
private fun ErrorSection(
    errorCode: String,
    errorDetail: String,
    onRetry: () -> Unit,
    onBack: () -> Unit,
) {
    Column(
        modifier = Modifier.fillMaxWidth(),
        verticalArrangement = Arrangement.spacedBy(14.dp),
    ) {
        Card(
            shape = RoundedCornerShape(24.dp),
            colors = CardDefaults.cardColors(
                containerColor = MaterialTheme.colorScheme.errorContainer,
                contentColor = MaterialTheme.colorScheme.onErrorContainer,
            ),
            modifier = Modifier.fillMaxWidth(),
        ) {
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(18.dp),
                verticalAlignment = Alignment.Top,
            ) {
                Icon(
                    imageVector = Icons.Rounded.Error,
                    contentDescription = null,
                    tint = MaterialTheme.colorScheme.error,
                    modifier = Modifier.size(28.dp),
                )
                Spacer(Modifier.width(14.dp))
                Column(
                    modifier = Modifier.weight(1f),
                    verticalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    Text(
                        text = stringResource(errorMessageRes(errorCode)),
                        style = MaterialTheme.typography.titleMedium,
                        fontWeight = FontWeight.SemiBold,
                    )
                    Text(
                        text = stringResource(
                            R.string.import_error_code_fmt,
                            errorCode.ifBlank { "UNKNOWN" },
                        ),
                        style = MaterialTheme.typography.labelMedium,
                        color = MaterialTheme.colorScheme.onErrorContainer.copy(alpha = 0.82f),
                    )
                    if (errorDetail.isNotBlank()) {
                        Text(
                            text = errorDetail,
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.onErrorContainer.copy(alpha = 0.85f),
                        )
                    }
                }
            }
        }
        Button(
            onClick = onRetry,
            shape = RoundedCornerShape(18.dp),
            modifier = Modifier
                .fillMaxWidth()
                .height(52.dp),
        ) {
            Icon(Icons.Rounded.Refresh, contentDescription = null)
            Spacer(Modifier.width(8.dp))
            Text(stringResource(R.string.import_retry), fontWeight = FontWeight.Medium)
        }
        FilledTonalButton(
            onClick = onBack,
            shape = RoundedCornerShape(18.dp),
            modifier = Modifier
                .fillMaxWidth()
                .height(52.dp),
        ) {
            Text(stringResource(R.string.import_back), fontWeight = FontWeight.Medium)
        }
    }
}

private fun errorCodeToStage(code: String): Int? = when (code) {
    "READ_FAILED" -> 0
    "ZIP_INVALID" -> 1
    "PAYLOAD_MISSING", "PLIST_INVALID", "BUNDLE_ID_MISSING" -> 2
    "EXECUTABLE_MISSING", "MACHO_INVALID", "FAIRPLAY_ENCRYPTED" -> 3
    "EXTRACT_FAILED", "IO_FAILED" -> 4
    "ICON_FAILED" -> 5
    else -> null
}

private fun errorMessageRes(code: String): Int = when (code) {
    "FAIRPLAY_ENCRYPTED" -> R.string.import_error_fairplay
    "ZIP_INVALID" -> R.string.import_error_zip
    "PAYLOAD_MISSING" -> R.string.import_error_payload
    "PLIST_INVALID" -> R.string.import_error_plist
    "BUNDLE_ID_MISSING" -> R.string.import_error_bundle_id
    "EXECUTABLE_MISSING" -> R.string.import_error_executable
    "MACHO_INVALID" -> R.string.import_error_macho
    "READ_FAILED" -> R.string.import_error_read
    "EXTRACT_FAILED" -> R.string.import_error_extract
    "ICON_FAILED" -> R.string.import_error_icon
    "IO_FAILED" -> R.string.import_error_io
    else -> R.string.import_error_unknown
}
