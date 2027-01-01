package com.berry.iparuntime

import android.content.Context
import android.content.Intent
import android.os.Bundle
import android.view.Choreographer
import android.view.MotionEvent
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.widget.Toast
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
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.imePadding
import androidx.compose.foundation.layout.navigationBarsPadding
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.statusBarsPadding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.KeyboardActions
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.rounded.Send
import androidx.compose.material.icons.rounded.BugReport
import androidx.compose.material.icons.rounded.ErrorOutline
import androidx.compose.material.icons.rounded.Keyboard
import androidx.compose.material3.BottomSheetDefaults
import androidx.compose.material3.Button
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.FilledTonalButton
import androidx.compose.material3.FilledTonalIconButton
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButtonDefaults
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.ModalBottomSheet
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.rememberModalBottomSheetState
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.focus.FocusRequester
import androidx.compose.ui.focus.focusRequester
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.ImeAction
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.dp
import androidx.compose.ui.viewinterop.AndroidView
import com.berry.iparuntime.ui.AppLocaleHelper
import com.berry.iparuntime.ui.BerryMaterialTheme
import com.berry.iparuntime.ui.SensorBridge
import java.io.File
import java.util.Locale
import java.util.concurrent.Executors
import kotlinx.coroutines.launch

/** 会话启动 / 运行失败时的错误快照（退出码 + 日志尾部）。 */
private data class SessionError(val exitCode: Int)

/** 全屏沉浸式 iOS 应用会话窗口：Edge-to-Edge SurfaceView + 实时 Mach-O 启动、触摸回传与首帧淡出。 */
class AppSessionActivity : ComponentActivity(), Choreographer.FrameCallback {
    companion object {
        const val EXTRA_SPACE_ID = "space_id"
        const val EXTRA_LABEL = "label"
        const val EXTRA_MACHO_PATH = "macho_path"
    }

    private val runner = Executors.newSingleThreadExecutor()
    private var ready by mutableStateOf(false)
    private var baseFrames = 0L
    private var vsyncActive = false
    private var sensorBridge: SensorBridge? = null
    private var sessionError by mutableStateOf<SessionError?>(null)
    private var errorLog by mutableStateOf("")
    private var userRequestedExit = false

    override fun attachBaseContext(newBase: Context) {
        super.attachBaseContext(AppLocaleHelper.wrapContext(newBase))
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        enableEdgeToEdge()

        sensorBridge = SensorBridge(this) { ax, ay, az, gx, gy, gz ->
            if (BirNative.loaded) {
                BirNative.updateMotion(ax, ay, az, gx, gy, gz)
            }
        }

        val spaceId = intent.getStringExtra(EXTRA_SPACE_ID) ?: "default"
        val label = intent.getStringExtra(EXTRA_LABEL) ?: "iOS App"
        val machoPath = intent.getStringExtra(EXTRA_MACHO_PATH) ?: ""
        val dm = resources.displayMetrics
        if (BirNative.loaded) {
            BirNative.startDisplay(spaceId, dm.widthPixels, dm.heightPixels)
            baseFrames = BirNative.presentedFrames()
        }

        if (!BirNative.loaded || machoPath.isBlank() || !File(machoPath).isFile) {
            Diagnostics.log(
                "session",
                "launch aborted: nativeLoaded=" + BirNative.loaded + ", machoPath=" + machoPath,
            )
            Diagnostics.endLaunch(-1, label, machoPath)
            sessionError = SessionError(-1)
            errorLog = runCatching { Diagnostics.sessionLogTail(this, 8000) }.getOrDefault("").takeLast(6000)
        } else if (BirNative.loaded) {
            val dataDir = File(filesDir, "spaces/$spaceId/root/var/mobile/Containers/Data/Application").apply { mkdirs() }
            Diagnostics.beginLaunch(label, machoPath)
            runner.execute {
                val rc = try {
                    BirNative.runMachO(machoPath, spaceId, dataDir.absolutePath)
                } catch (t: Throwable) {
                    Diagnostics.log("session", "runMachO threw " + t.javaClass.name + ": " + t.message)
                    -1002
                }
                Diagnostics.endLaunch(rc, label, machoPath)
                runOnUiThread {
                    if (isFinishing || isDestroyed) return@runOnUiThread
                    if (userRequestedExit) {
                        finish()
                        return@runOnUiThread
                    }
                    if (rc == 0) {
                        finish()
                    } else {
                        errorLog = runCatching {
                            Diagnostics.sessionLogTail(this@AppSessionActivity, 8000)
                        }.getOrDefault("").takeLast(6000)
                        sessionError = SessionError(rc)
                    }
                }
            }
        }

        setContent {
            BerryMaterialTheme {
                var showKeyboardSheet by remember { mutableStateOf(false) }
                val isZh = remember { AppLocaleHelper.getLanguage(this@AppSessionActivity).startsWith("zh") }

                Box(Modifier.fillMaxSize().background(MaterialTheme.colorScheme.surface)) {
                    AndroidView(
                        modifier = Modifier.fillMaxSize(),
                        factory = { ctx ->
                            SurfaceView(ctx).apply {
                                holder.addCallback(object : SurfaceHolder.Callback {
                                    override fun surfaceCreated(h: SurfaceHolder) {
                                        if (BirNative.loaded) BirNative.attachSurface(h.surface)
                                        if (!vsyncActive) {
                                            vsyncActive = true
                                            Choreographer.getInstance().postFrameCallback(this@AppSessionActivity)
                                        }
                                    }
                                    override fun surfaceChanged(h: SurfaceHolder, f: Int, w: Int, ht: Int) = Unit
                                    override fun surfaceDestroyed(h: SurfaceHolder) {
                                        vsyncActive = false
                                        if (BirNative.loaded) BirNative.attachSurface(null)
                                    }
                                })
                                setOnTouchListener { _, ev ->
                                    if (BirNative.loaded) {
                                        val phase = when (ev.actionMasked) {
                                            MotionEvent.ACTION_DOWN -> 0
                                            MotionEvent.ACTION_MOVE -> 1
                                            MotionEvent.ACTION_UP -> 2
                                            MotionEvent.ACTION_CANCEL -> 3
                                            else -> -1
                                        }
                                        if (phase >= 0) {
                                            BirNative.sendTouchPhase(phase, ev.x.toInt(), ev.y.toInt())
                                        }
                                    }
                                    true
                                }
                            }
                        },
                    )
                    AnimatedVisibility(visible = !ready && sessionError == null, exit = fadeOut()) {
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

                    // M3 Expressive 顶部右侧悬浮软键盘胶囊按钮（透明安全区适配）
                    FilledTonalIconButton(
                        onClick = { showKeyboardSheet = true },
                        shape = CircleShape,
                        colors = IconButtonDefaults.filledTonalIconButtonColors(
                            containerColor = MaterialTheme.colorScheme.secondaryContainer.copy(alpha = 0.78f),
                            contentColor = MaterialTheme.colorScheme.onSecondaryContainer,
                        ),
                        modifier = Modifier
                            .align(Alignment.TopEnd)
                            .statusBarsPadding()
                            .padding(top = 8.dp, end = 12.dp)
                            .size(width = 48.dp, height = 36.dp),
                    ) {
                        Icon(
                            imageVector = Icons.Rounded.Keyboard,
                            contentDescription = if (isZh) "打开软键盘" else "Open keyboard",
                            modifier = Modifier.size(20.dp),
                        )
                    }

                    // 启动失败 / 运行异常的全屏 M3 Tonal 错误遮罩（隐藏加载遮罩）
                    sessionError?.let { err ->
                        SessionErrorOverlay(
                            exitCode = err.exitCode,
                            errorLog = errorLog,
                            onViewDiagnostics = {
                                startActivity(Intent(this@AppSessionActivity, DiagnosticsActivity::class.java))
                            },
                            onCopySummary = {
                                runCatching {
                                    Diagnostics.copyToClipboard(
                                        this@AppSessionActivity,
                                        Diagnostics.summaryText(this@AppSessionActivity),
                                    )
                                }
                                Toast.makeText(
                                    this@AppSessionActivity,
                                    R.string.diag_copied,
                                    Toast.LENGTH_SHORT,
                                ).show()
                            },
                            onRetry = {
                                finish()
                                startActivity(intent)
                            },
                            onBack = { finish() },
                        )
                    }

                    if (showKeyboardSheet) {
                        SoftKeyboardSheet(
                            isZh = isZh,
                            onSend = { input ->
                                if (BirNative.loaded) {
                                    BirNative.sendText(input)
                                }
                            },
                            onDismiss = { showKeyboardSheet = false },
                        )
                    }
                }
            }
        }
    }

    override fun doFrame(frameTimeNanos: Long) {
        if (!vsyncActive) return
        if (BirNative.loaded && !ready && BirNative.presentedFrames() > baseFrames) {
            ready = true
        }
        Choreographer.getInstance().postFrameCallback(this)
    }

    override fun onResume() {
        super.onResume()
        sensorBridge?.start()
    }

    override fun onPause() {
        sensorBridge?.stop()
        super.onPause()
    }

    override fun onDestroy() {
        sensorBridge?.stop()
        vsyncActive = false
        userRequestedExit = true
        if (BirNative.loaded) {
            BirNative.requestQuit()
            BirNative.attachSurface(null)
        }
        runner.shutdownNow()
        super.onDestroy()
    }
}

@Composable
private fun SessionErrorOverlay(
    exitCode: Int,
    errorLog: String,
    onViewDiagnostics: () -> Unit,
    onCopySummary: () -> Unit,
    onRetry: () -> Unit,
    onBack: () -> Unit,
) {
    val logText = if (errorLog.isBlank()) stringResource(R.string.diag_empty_logs) else errorLog
    Box(
        modifier = Modifier
            .fillMaxSize()
            .background(MaterialTheme.colorScheme.surface)
            .statusBarsPadding()
            .navigationBarsPadding()
            .padding(24.dp),
        contentAlignment = Alignment.Center,
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .verticalScroll(rememberScrollState()),
            horizontalAlignment = Alignment.CenterHorizontally,
            verticalArrangement = Arrangement.spacedBy(12.dp),
        ) {
            Icon(
                imageVector = Icons.Rounded.ErrorOutline,
                contentDescription = null,
                tint = MaterialTheme.colorScheme.error,
                modifier = Modifier.size(56.dp),
            )
            Text(
                text = stringResource(R.string.session_failed_title),
                style = MaterialTheme.typography.headlineSmall,
                fontWeight = FontWeight.SemiBold,
                textAlign = TextAlign.Center,
            )
            Text(
                text = stringResource(R.string.session_failed_desc),
                style = MaterialTheme.typography.bodyMedium,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
                textAlign = TextAlign.Center,
            )
            Text(
                text = stringResource(R.string.session_error_code, exitCode),
                style = MaterialTheme.typography.labelLarge,
                fontWeight = FontWeight.SemiBold,
                color = MaterialTheme.colorScheme.error,
            )
            Card(
                shape = RoundedCornerShape(20.dp),
                colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainerLow),
                modifier = Modifier.fillMaxWidth(),
            ) {
                Box(
                    modifier = Modifier
                        .fillMaxWidth()
                        .height(180.dp)
                        .verticalScroll(rememberScrollState())
                        .padding(14.dp),
                ) {
                    Text(
                        text = logText,
                        style = MaterialTheme.typography.bodySmall,
                        fontFamily = FontFamily.Monospace,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                }
            }
            Button(
                onClick = onViewDiagnostics,
                shape = RoundedCornerShape(18.dp),
                modifier = Modifier
                    .fillMaxWidth()
                    .height(52.dp),
            ) {
                Icon(Icons.Rounded.BugReport, contentDescription = null)
                Spacer(Modifier.width(8.dp))
                Text(stringResource(R.string.session_view_diag), fontWeight = FontWeight.Medium)
            }
            FilledTonalButton(
                onClick = onCopySummary,
                shape = RoundedCornerShape(18.dp),
                modifier = Modifier
                    .fillMaxWidth()
                    .height(52.dp),
            ) {
                Text(stringResource(R.string.session_copy_summary), fontWeight = FontWeight.Medium)
            }
            FilledTonalButton(
                onClick = onRetry,
                shape = RoundedCornerShape(18.dp),
                modifier = Modifier
                    .fillMaxWidth()
                    .height(52.dp),
            ) {
                Text(stringResource(R.string.session_retry), fontWeight = FontWeight.Medium)
            }
            TextButton(onClick = onBack) {
                Text(stringResource(R.string.session_back))
            }
        }
    }
}

@OptIn(ExperimentalMaterial3Api::class)
@Composable
private fun SoftKeyboardSheet(
    isZh: Boolean,
    onSend: (String) -> Unit,
    onDismiss: () -> Unit,
) {
    val sheetState = rememberModalBottomSheetState(skipPartiallyExpanded = true)
    val scope = rememberCoroutineScope()
    val focusRequester = remember { FocusRequester() }
    var input by remember { mutableStateOf("") }

    val submitAndClose: () -> Unit = {
        val text = input
        if (text.isNotEmpty()) {
            onSend(text)
            input = ""
            scope.launch {
                sheetState.hide()
            }.invokeOnCompletion {
                onDismiss()
            }
        }
    }

    ModalBottomSheet(
        onDismissRequest = onDismiss,
        sheetState = sheetState,
        dragHandle = { BottomSheetDefaults.DragHandle() },
        shape = RoundedCornerShape(topStart = 28.dp, topEnd = 28.dp),
        containerColor = MaterialTheme.colorScheme.surfaceContainerLow,
    ) {
        LaunchedEffect(Unit) {
            runCatching { focusRequester.requestFocus() }
        }
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .navigationBarsPadding()
                .imePadding()
                .padding(horizontal = 20.dp)
                .padding(bottom = 24.dp),
            verticalArrangement = Arrangement.spacedBy(14.dp),
        ) {
            Text(
                text = if (isZh) "软键盘输入" else "Soft Keyboard",
                style = MaterialTheme.typography.titleLarge,
                fontWeight = FontWeight.SemiBold,
            )
            OutlinedTextField(
                value = input,
                onValueChange = { input = it },
                modifier = Modifier
                    .fillMaxWidth()
                    .focusRequester(focusRequester),
                shape = RoundedCornerShape(18.dp),
                placeholder = {
                    Text(if (isZh) "输入要发送到应用的文本…" else "Type text to send…")
                },
                singleLine = true,
                keyboardOptions = KeyboardOptions(imeAction = ImeAction.Send),
                keyboardActions = KeyboardActions(onSend = { submitAndClose() }),
            )
            FilledTonalButton(
                onClick = submitAndClose,
                enabled = input.isNotEmpty(),
                shape = RoundedCornerShape(18.dp),
                modifier = Modifier.fillMaxWidth(),
            ) {
                Icon(
                    imageVector = Icons.AutoMirrored.Rounded.Send,
                    contentDescription = null,
                    modifier = Modifier.size(18.dp),
                )
                Spacer(Modifier.width(8.dp))
                Text(
                    text = if (isZh) "发送" else "Send",
                    fontWeight = FontWeight.Medium,
                )
            }
        }
    }
}
