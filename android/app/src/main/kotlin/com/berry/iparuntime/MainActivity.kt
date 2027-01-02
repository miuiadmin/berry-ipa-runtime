package com.berry.iparuntime

import android.content.Context
import android.content.Intent
import android.content.pm.ApplicationInfo
import android.graphics.BitmapFactory
import android.net.Uri
import android.os.Bundle
import android.provider.OpenableColumns
import android.view.Surface
import android.widget.Toast
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.ExperimentalFoundationApi
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.combinedClickable
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.grid.GridCells
import androidx.compose.foundation.lazy.grid.LazyVerticalGrid
import androidx.compose.foundation.lazy.grid.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.rounded.Add
import androidx.compose.material.icons.rounded.CleaningServices
import androidx.compose.material.icons.rounded.DeleteOutline
import androidx.compose.material.icons.rounded.Download
import androidx.compose.material.icons.rounded.FactCheck
import androidx.compose.material.icons.rounded.Layers
import androidx.compose.material.icons.rounded.PhoneIphone
import androidx.compose.material.icons.rounded.PlayArrow
import androidx.compose.material.icons.rounded.Settings
import androidx.compose.material.icons.rounded.WarningAmber
import androidx.compose.material3.BottomSheetDefaults
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.ExtendedFloatingActionButton
import androidx.compose.material3.FilledTonalButton
import androidx.compose.material3.FilterChip
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LargeTopAppBar
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.ModalBottomSheet
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Surface as ComposeSurface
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
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.input.nestedscroll.nestedScroll
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.berry.iparuntime.ui.AppAuditSheet
import com.berry.iparuntime.ui.AppAuditUiData
import com.berry.iparuntime.ui.AppLocaleHelper
import com.berry.iparuntime.ui.BerryMaterialTheme
import java.io.File
import java.util.concurrent.Executors

object BirNative {
    val loaded: Boolean = runCatching { System.loadLibrary("bir_android"); true }.getOrDefault(false)
    @JvmStatic external fun version(): String
    @JvmStatic external fun startAutomation(baseDir: String)
    @JvmStatic external fun startDisplay(spaceId: String, width: Int, height: Int): Boolean
    @JvmStatic external fun attachSurface(surface: Surface?)
    @JvmStatic external fun runMachO(path: String, spaceId: String, dataDir: String): Int
    @JvmStatic external fun presentedFrames(): Long
    @JvmStatic external fun sendTouch(x: Int, y: Int): Boolean
    @JvmStatic external fun sendTouchPhase(phase: Int, x: Int, y: Int): Boolean
    @JvmStatic external fun setStubMissing(enabled: Boolean)
    @JvmStatic external fun gpuName(): String
    @JvmStatic external fun sendText(text: String)
    @JvmStatic external fun requestQuit()
    @JvmStatic external fun updateMotion(ax: Float, ay: Float, az: Float, gx: Float, gy: Float, gz: Float)
    @JvmStatic external fun installIpa(baseDir: String, spaceId: String, ipaPath: String): String
    @JvmStatic external fun installIpaTracked(baseDir: String, spaceId: String, ipaPath: String): String
    @JvmStatic external fun installProgress(): String
    @JvmStatic external fun listApps(baseDir: String, spaceId: String): String
    @JvmStatic external fun clearAppData(baseDir: String, spaceId: String, bundleId: String): Boolean
    @JvmStatic external fun uninstallApp(baseDir: String, spaceId: String, bundleId: String): Boolean
    @JvmStatic external fun auditMachO(path: String): String
    @JvmStatic external fun diagInit(logPath: String)
    @JvmStatic external fun diagLog(level: Int, tag: String, message: String)
    @JvmStatic external fun diagTail(maxBytes: Int): String
}

data class SpaceUiItem(val id: String, val name: String)
data class AppUiItem(
    val bundleId: String,
    val label: String,
    val version: String,
    val minIos: String,
    val machoPath: String,
    val iconPath: String = "",
)

/**
 * 极薄 Material Design 3 Expressive + Monet 动态取色 Android 宿主壳：
 * - 默认简体中文，支持全屏设置页一键切换语言；
 * - 应用图标与主卡片统一采用 Berry 3 浏览器同款白底深蓝线稿莓果标识；
 * - 所有 .ipa 解析、安装与执行全部交由 C++20 `core/`（BirNative）完成。
 */
class MainActivity : ComponentActivity() {
    private val io = Executors.newSingleThreadExecutor()
    private var activeSpaceIdState by mutableStateOf("default")
    private var appsState by mutableStateOf<List<AppUiItem>>(emptyList())
    private var pendingUpdate by mutableStateOf<UpdateInfo?>(null)
    private var diagIssuePending by mutableStateOf(false)
    private var appliedLanguage: String = AppLocaleHelper.LANG_ZH_CN

    private val pickIpa = registerForActivityResult(ActivityResultContracts.OpenDocument()) { uri ->
        if (uri != null) launchImportActivity(uri, null)
    }

    private val openSettingsLauncher = registerForActivityResult(ActivityResultContracts.StartActivityForResult()) {
        // 如果用户在全屏设置页切换了语言，立即重建主界面刷新文案
        if (AppLocaleHelper.getLanguage(this) != appliedLanguage) {
            recreate()
        }
    }

    override fun attachBaseContext(newBase: Context) {
        super.attachBaseContext(AppLocaleHelper.wrapContext(newBase))
    }

    private fun reloadApps(spaceId: String) {
        if (!BirNative.loaded) { appsState = emptyList(); return }
        val raw = BirNative.listApps(filesDir.absolutePath, spaceId)
        appsState = raw.lineSequence().filter { it.isNotBlank() }.mapNotNull { line ->
            val p = line.split('|')
            if (p.size >= 5) AppUiItem(p[0], p[1], p[2], p[3], p[4], p.getOrElse(5) { "" }) else null
        }.toList()
    }

    private fun queryDisplayName(uri: Uri): String {
        val queried = runCatching {
            contentResolver.query(uri, arrayOf(OpenableColumns.DISPLAY_NAME), null, null, null)?.use { c ->
                if (c.moveToFirst()) {
                    val idx = c.getColumnIndex(OpenableColumns.DISPLAY_NAME)
                    if (idx >= 0) c.getString(idx) else null
                } else null
            }
        }.getOrNull()
        return queried?.takeIf { it.isNotBlank() }
            ?: uri.lastPathSegment?.substringAfterLast('/')?.takeIf { it.isNotBlank() }
            ?: "app.ipa"
    }

    private fun launchImportActivity(uri: Uri, displayName: String?) {
        val name = displayName?.takeIf { it.isNotBlank() } ?: queryDisplayName(uri)
        startActivity(
            Intent(this, ImportActivity::class.java).apply {
                putExtra(ImportActivity.EXTRA_SPACE_ID, activeSpaceIdState)
                putExtra(ImportActivity.EXTRA_IPA_URI, uri.toString())
                putExtra(ImportActivity.EXTRA_DISPLAY_NAME, name)
            },
        )
    }

    private fun isIpaViewIntent(intent: Intent?): Boolean {
        if (intent?.action != Intent.ACTION_VIEW) return false
        val uri = intent.data ?: return false
        val last = uri.lastPathSegment?.lowercase().orEmpty()
        val path = uri.path?.lowercase().orEmpty()
        return last.endsWith(".ipa") || path.endsWith(".ipa")
    }

    private fun handleE2eLaunchIntent(intent: Intent?) {
        val macho = intent?.getStringExtra("bir_e2e_macho") ?: return
        val space = intent.getStringExtra("bir_e2e_space") ?: "default"
        val label = intent.getStringExtra("bir_e2e_label") ?: "App"
        intent.removeExtra("bir_e2e_macho")
        startActivity(
            Intent(this, AppSessionActivity::class.java).apply {
                putExtra(AppSessionActivity.EXTRA_SPACE_ID, space)
                putExtra(AppSessionActivity.EXTRA_LABEL, label)
                putExtra(AppSessionActivity.EXTRA_MACHO_PATH, macho)
            },
        )
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        enableEdgeToEdge()
        if ((applicationInfo.flags and ApplicationInfo.FLAG_DEBUGGABLE) != 0 && BirNative.loaded) {
            runCatching { BirNative.startAutomation(filesDir.absolutePath) }
        }
        handleE2eLaunchIntent(intent)
        appliedLanguage = AppLocaleHelper.getLanguage(this)
        if (BirNative.loaded) {
            BirNative.setStubMissing(AppLocaleHelper.getStubMissing(this))
        }
        diagIssuePending = runCatching { Diagnostics.hasPendingIssue(this) }.getOrDefault(false)
        runCatching { Diagnostics.log("main", "MainActivity created") }
        reloadApps(activeSpaceIdState)

        // 处理外部应用 / 文件管理器以 ACTION_VIEW 打开的 .ipa
        if (savedInstanceState == null && isIpaViewIntent(intent)) {
            intent.data?.let { uri -> launchImportActivity(uri, null) }
        }

        // 启动时自动检查 GitHub 最新 Release（发现新版本后在首页展示 Tonal 横幅）
        if (UpdateChecker.isAutoCheckEnabled(this)) {
            io.execute {
                val result = UpdateChecker.checkLatestBlocking(applicationContext)
                result.getOrNull()?.let { info ->
                    runOnUiThread {
                        if (!isDestroyed) pendingUpdate = info
                    }
                }
            }
        }

        val coreVersion = if (BirNative.loaded) BirNative.version() else "0.1.1-beta.5"
        val defaultLabel = getString(R.string.default_space)

        setContent {
            BerryMaterialTheme {
                SpaceHomeScreen(
                    coreVersion = coreVersion,
                    initialSpaces = remember(defaultLabel) { listOf(SpaceUiItem("default", defaultLabel)) },
                    apps = appsState,
                    updateInfo = pendingUpdate,
                    diagBanner = diagIssuePending,
                    onOpenDiagnostics = {
                        runCatching { Diagnostics.acknowledgeIssue(this) }
                        diagIssuePending = false
                        startActivity(Intent(this, DiagnosticsActivity::class.java))
                    },
                    onOpenUpdate = {
                        startActivity(Intent(this, UpdateActivity::class.java))
                    },
                    onSpaceChanged = { sid -> activeSpaceIdState = sid; reloadApps(sid) },
                    onImportIpa = { pickIpa.launch(arrayOf("*/*")) },
                    onOpenSettings = {
                        openSettingsLauncher.launch(
                            Intent(this, SettingsActivity::class.java).apply {
                                putExtra(SettingsActivity.EXTRA_SPACE_ID, activeSpaceIdState)
                            },
                        )
                    },
                    onClearAppData = { app, sid ->
                        if (BirNative.loaded) BirNative.clearAppData(filesDir.absolutePath, sid, app.bundleId)
                        reloadApps(sid)
                    },
                    onUninstallApp = { app, sid ->
                        if (BirNative.loaded) BirNative.uninstallApp(filesDir.absolutePath, sid, app.bundleId)
                        reloadApps(sid)
                    },
                    onLaunchApp = { app, spaceId ->
                        startActivity(
                            Intent(this, AppSessionActivity::class.java).apply {
                                putExtra(AppSessionActivity.EXTRA_SPACE_ID, spaceId)
                                putExtra(AppSessionActivity.EXTRA_LABEL, app.label)
                                putExtra(AppSessionActivity.EXTRA_MACHO_PATH, app.machoPath)
                            },
                        )
                    },
                )
            }
        }
    }

    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        setIntent(intent)
        handleE2eLaunchIntent(intent)
        if (isIpaViewIntent(intent)) {
            intent.data?.let { uri -> launchImportActivity(uri, null) }
        }
    }

    override fun onResume() {
        super.onResume()
        // 从全屏导入页 / 设置页 / 诊断页返回时刷新应用网格与异常提示状态
        reloadApps(activeSpaceIdState)
        diagIssuePending = runCatching { Diagnostics.hasPendingIssue(this) }.getOrDefault(false)
    }

    override fun onDestroy() {
        io.shutdownNow()
        super.onDestroy()
    }
}

@OptIn(ExperimentalMaterial3Api::class, ExperimentalFoundationApi::class)
@Composable
private fun SpaceHomeScreen(
    coreVersion: String,
    initialSpaces: List<SpaceUiItem>,
    apps: List<AppUiItem>,
    updateInfo: UpdateInfo?,
    diagBanner: Boolean,
    onOpenDiagnostics: () -> Unit,
    onOpenUpdate: () -> Unit,
    onSpaceChanged: (String) -> Unit,
    onImportIpa: () -> Unit,
    onOpenSettings: () -> Unit,
    onClearAppData: (AppUiItem, String) -> Unit,
    onUninstallApp: (AppUiItem, String) -> Unit,
    onLaunchApp: (AppUiItem, String) -> Unit,
) {
    val scrollBehavior = TopAppBarDefaults.exitUntilCollapsedScrollBehavior()
    val context = LocalContext.current
    var spaces by remember(initialSpaces) { mutableStateOf(initialSpaces) }
    var activeSpaceId by remember { mutableStateOf(initialSpaces.first().id) }
    var managingApp by remember { mutableStateOf<AppUiItem?>(null) }
    var auditData by remember { mutableStateOf<AppAuditUiData?>(null) }

    Scaffold(
        modifier = Modifier.nestedScroll(scrollBehavior.nestedScrollConnection),
        containerColor = MaterialTheme.colorScheme.surface,
        topBar = {
            LargeTopAppBar(
                title = {
                    Text(
                        text = stringResource(R.string.app_name),
                        fontWeight = FontWeight.SemiBold,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                },
                actions = {
                    IconButton(onClick = onOpenSettings) {
                        Icon(Icons.Rounded.Settings, contentDescription = stringResource(R.string.settings_title))
                    }
                },
                scrollBehavior = scrollBehavior,
                colors = TopAppBarDefaults.largeTopAppBarColors(
                    containerColor = MaterialTheme.colorScheme.surface,
                    scrolledContainerColor = MaterialTheme.colorScheme.surfaceContainer,
                ),
            )
        },
        floatingActionButton = {
            ExtendedFloatingActionButton(
                onClick = onImportIpa,
                icon = { Icon(Icons.Rounded.Add, contentDescription = null) },
                text = { Text(stringResource(R.string.import_ipa), fontWeight = FontWeight.Medium) },
                shape = RoundedCornerShape(20.dp),
            )
        },
    ) { innerPadding ->
        Column(
            modifier = Modifier
                .fillMaxSize()
                .padding(innerPadding)
                .padding(horizontal = 16.dp),
        ) {
            // 上次运行异常时的 M3 Tonal 诊断提示卡片
            if (diagBanner) {
                Card(
                    shape = RoundedCornerShape(24.dp),
                    colors = CardDefaults.cardColors(
                        containerColor = MaterialTheme.colorScheme.errorContainer,
                        contentColor = MaterialTheme.colorScheme.onErrorContainer,
                    ),
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Row(
                        modifier = Modifier.padding(horizontal = 16.dp, vertical = 12.dp),
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        Icon(
                            imageVector = Icons.Rounded.WarningAmber,
                            contentDescription = null,
                            modifier = Modifier.size(22.dp),
                        )
                        Spacer(Modifier.width(12.dp))
                        Text(
                            text = stringResource(R.string.diag_no_crash_banner),
                            style = MaterialTheme.typography.titleSmall,
                            fontWeight = FontWeight.SemiBold,
                            modifier = Modifier.weight(1f),
                            maxLines = 3,
                            overflow = TextOverflow.Ellipsis,
                        )
                        Spacer(Modifier.width(8.dp))
                        FilledTonalButton(
                            onClick = onOpenDiagnostics,
                            shape = RoundedCornerShape(16.dp),
                            contentPadding = PaddingValues(horizontal = 14.dp, vertical = 8.dp),
                        ) {
                            Text(
                                text = stringResource(R.string.diag_view),
                                maxLines = 1,
                            )
                        }
                    }
                }
                Spacer(Modifier.height(12.dp))
            }

            // 发现新版本时的 M3 Tonal 更新提示横幅
            if (updateInfo != null) {
                Card(
                    shape = RoundedCornerShape(24.dp),
                    colors = CardDefaults.cardColors(
                        containerColor = MaterialTheme.colorScheme.tertiaryContainer,
                        contentColor = MaterialTheme.colorScheme.onTertiaryContainer,
                    ),
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Row(
                        modifier = Modifier.padding(horizontal = 16.dp, vertical = 12.dp),
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        Icon(
                            imageVector = Icons.Rounded.Download,
                            contentDescription = null,
                            modifier = Modifier.size(22.dp),
                        )
                        Spacer(Modifier.width(12.dp))
                        Text(
                            text = stringResource(R.string.update_banner_title, updateInfo.version),
                            style = MaterialTheme.typography.titleSmall,
                            fontWeight = FontWeight.SemiBold,
                            modifier = Modifier.weight(1f),
                            maxLines = 2,
                            overflow = TextOverflow.Ellipsis,
                        )
                        Spacer(Modifier.width(8.dp))
                        FilledTonalButton(
                            onClick = onOpenUpdate,
                            shape = RoundedCornerShape(16.dp),
                            contentPadding = PaddingValues(horizontal = 14.dp, vertical = 8.dp),
                        ) {
                            Text(
                                text = stringResource(R.string.update_banner_action),
                                maxLines = 1,
                            )
                        }
                    }
                }
                Spacer(Modifier.height(12.dp))
            }

            // M3 Tonal 运行时状态概览卡片（使用 Berry 3 同款白底深蓝线稿莓果标志）
            Card(
                shape = MaterialTheme.shapes.large,
                colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainerLow),
                modifier = Modifier.fillMaxWidth(),
            ) {
                Row(
                    modifier = Modifier.padding(horizontal = 18.dp, vertical = 14.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Box(
                        contentAlignment = Alignment.Center,
                        modifier = Modifier
                            .size(44.dp)
                            .clip(RoundedCornerShape(14.dp))
                            .background(Color.White)
                            .padding(5.dp),
                    ) {
                        Image(
                            painter = painterResource(R.drawable.ic_berry_mark),
                            contentDescription = null,
                            modifier = Modifier.fillMaxSize(),
                        )
                    }
                    Spacer(Modifier.width(14.dp))
                    Column(Modifier.weight(1f)) {
                        Text(
                            text = stringResource(R.string.engine_subtitle),
                            style = MaterialTheme.typography.titleSmall,
                            fontWeight = FontWeight.SemiBold,
                        )
                        Text(
                            text = "Core $coreVersion · Vulkan / Clean-room",
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                }
            }

            Spacer(Modifier.height(14.dp))

            // M3 FilterChip 横向虚拟空间切换栏
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .horizontalScroll(rememberScrollState()),
                horizontalArrangement = Arrangement.spacedBy(8.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                for (sp in spaces) {
                    FilterChip(
                        selected = sp.id == activeSpaceId,
                        onClick = { activeSpaceId = sp.id; onSpaceChanged(sp.id) },
                        label = { Text(sp.name) },
                        leadingIcon = if (sp.id == activeSpaceId) {
                            { Icon(Icons.Rounded.Layers, contentDescription = null, modifier = Modifier.size(16.dp)) }
                        } else null,
                        shape = CircleShape,
                    )
                }
                FilterChip(
                    selected = false,
                    onClick = {
                        val idx = spaces.size + 1
                        val ns = SpaceUiItem("space-$idx", context.getString(R.string.space_indexed, idx))
                        spaces = spaces + ns
                        activeSpaceId = ns.id
                        onSpaceChanged(ns.id)
                    },
                    label = { Text(stringResource(R.string.new_space)) },
                    leadingIcon = { Icon(Icons.Rounded.Add, contentDescription = null, modifier = Modifier.size(16.dp)) },
                    shape = CircleShape,
                )
            }

            Spacer(Modifier.height(16.dp))

            if (apps.isEmpty()) {
                // M3 Tonal 空态引导卡片
                Card(
                    shape = MaterialTheme.shapes.extraLarge,
                    colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainerLowest),
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Column(
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(horizontal = 24.dp, vertical = 40.dp),
                        horizontalAlignment = Alignment.CenterHorizontally,
                    ) {
                        Box(
                            contentAlignment = Alignment.Center,
                            modifier = Modifier
                                .size(64.dp)
                                .clip(RoundedCornerShape(22.dp))
                                .background(MaterialTheme.colorScheme.secondaryContainer),
                        ) {
                            Icon(
                                Icons.Rounded.PhoneIphone,
                                contentDescription = null,
                                tint = MaterialTheme.colorScheme.onSecondaryContainer,
                                modifier = Modifier.size(32.dp),
                            )
                        }
                        Spacer(Modifier.height(16.dp))
                        Text(
                            text = stringResource(R.string.empty_title),
                            style = MaterialTheme.typography.titleMedium,
                            fontWeight = FontWeight.SemiBold,
                        )
                        Spacer(Modifier.height(6.dp))
                        Text(
                            text = stringResource(R.string.empty_subtitle),
                            style = MaterialTheme.typography.bodyMedium,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                            textAlign = TextAlign.Center,
                        )
                    }
                }
            } else {
                LazyVerticalGrid(
                    columns = GridCells.Fixed(4),
                    contentPadding = PaddingValues(bottom = 96.dp),
                    horizontalArrangement = Arrangement.spacedBy(12.dp),
                    verticalArrangement = Arrangement.spacedBy(20.dp),
                    modifier = Modifier.weight(1f),
                ) {
                    items(apps, key = { it.bundleId }) { app ->
                        Column(
                            horizontalAlignment = Alignment.CenterHorizontally,
                            modifier = Modifier.combinedClickable(
                                onClick = { onLaunchApp(app, activeSpaceId) },
                                onLongClick = { managingApp = app },
                            ),
                        ) {
                            val iconBmp = remember(app.iconPath) {
                                if (app.iconPath.isNotBlank() && File(app.iconPath).isFile) {
                                    BitmapFactory.decodeFile(app.iconPath)?.asImageBitmap()
                                } else null
                            }
                            ComposeSurface(
                                shape = RoundedCornerShape(20.dp),
                                color = MaterialTheme.colorScheme.primaryContainer,
                                modifier = Modifier.size(64.dp),
                            ) {
                                if (iconBmp != null) {
                                    Image(bitmap = iconBmp, contentDescription = app.label, modifier = Modifier.fillMaxSize())
                                } else {
                                    Box(contentAlignment = Alignment.Center) {
                                        Text(
                                            text = app.label.take(1).uppercase(),
                                            style = MaterialTheme.typography.headlineSmall,
                                            fontWeight = FontWeight.Bold,
                                            color = MaterialTheme.colorScheme.onPrimaryContainer,
                                        )
                                    }
                                }
                            }
                            Spacer(Modifier.height(6.dp))
                            Text(
                                text = app.label,
                                style = MaterialTheme.typography.labelMedium,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                                textAlign = TextAlign.Center,
                            )
                        }
                    }
                }
            }
        }
    }

    // M3 应用长按管理 ModalBottomSheet
    managingApp?.let { app ->
        ModalBottomSheet(
            onDismissRequest = { managingApp = null },
            dragHandle = { BottomSheetDefaults.DragHandle() },
            shape = RoundedCornerShape(topStart = 28.dp, topEnd = 28.dp),
            containerColor = MaterialTheme.colorScheme.surfaceContainerLow,
        ) {
            Column(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(horizontal = 20.dp)
                    .padding(bottom = 32.dp),
                verticalArrangement = Arrangement.spacedBy(6.dp),
            ) {
                Text(app.label, style = MaterialTheme.typography.titleLarge, fontWeight = FontWeight.SemiBold)
                Text(
                    "${app.bundleId} · v${app.version} · iOS ${app.minIos}+",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                Spacer(Modifier.height(8.dp))
                FilledTonalButton(
                    onClick = { managingApp = null; onLaunchApp(app, activeSpaceId) },
                    shape = RoundedCornerShape(18.dp),
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Icon(Icons.Rounded.PlayArrow, contentDescription = null)
                    Spacer(Modifier.width(8.dp))
                    Text(stringResource(R.string.launch_app))
                }
                FilledTonalButton(
                    onClick = {
                        managingApp = null
                        val raw = if (BirNative.loaded) {
                            runCatching { BirNative.auditMachO(app.machoPath) }.getOrElse { "ERR|${it.message}" }
                        } else {
                            "ERR|native unavailable"
                        }
                        if (raw.startsWith("OK|")) {
                            val p = raw.split('|')
                            auditData = AppAuditUiData(
                                appLabel = app.label,
                                arch = p.getOrElse(1) { "arm64" },
                                minIos = p.getOrElse(2) { app.minIos }.ifBlank { app.minIos },
                                encrypted = p.getOrElse(3) { "0" } == "1",
                                resolvedCount = p.getOrElse(4) { "0" }.toIntOrNull() ?: 0,
                                totalCount = p.getOrElse(5) { "0" }.toIntOrNull() ?: 0,
                                missingSymbols = p.getOrElse(6) { "" }
                                    .split(',')
                                    .map { it.trim() }
                                    .filter { it.isNotEmpty() },
                            )
                        } else {
                            Toast.makeText(context, raw.removePrefix("ERR|"), Toast.LENGTH_LONG).show()
                        }
                    },
                    shape = RoundedCornerShape(18.dp),
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Icon(Icons.Rounded.FactCheck, contentDescription = null)
                    Spacer(Modifier.width(8.dp))
                    Text(stringResource(R.string.audit_compat))
                }
                FilledTonalButton(
                    onClick = { onClearAppData(app, activeSpaceId); managingApp = null },
                    shape = RoundedCornerShape(18.dp),
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Icon(Icons.Rounded.CleaningServices, contentDescription = null)
                    Spacer(Modifier.width(8.dp))
                    Text(stringResource(R.string.clear_data))
                }
                FilledTonalButton(
                    onClick = { onUninstallApp(app, activeSpaceId); managingApp = null },
                    shape = RoundedCornerShape(18.dp),
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Icon(Icons.Rounded.DeleteOutline, contentDescription = null)
                    Spacer(Modifier.width(8.dp))
                    Text(stringResource(R.string.uninstall))
                }
            }
        }
    }

    auditData?.let { data ->
        AppAuditSheet(
            data = data,
            onDismiss = { auditData = null },
        )
    }
}
