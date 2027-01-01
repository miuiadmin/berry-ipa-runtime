package com.berry.iparuntime

import android.content.Intent
import android.graphics.BitmapFactory
import android.net.Uri
import android.os.Bundle
import android.view.Surface
import android.widget.Toast
import androidx.compose.foundation.Image
import androidx.compose.ui.graphics.asImageBitmap
import java.io.File
import java.util.concurrent.Executors
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.ExperimentalFoundationApi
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
import androidx.compose.material.icons.rounded.DeleteOutline
import androidx.compose.material.icons.rounded.FactCheck
import androidx.compose.material.icons.rounded.Layers
import androidx.compose.material.icons.rounded.Memory
import androidx.compose.material.icons.rounded.PlayArrow
import androidx.compose.material.icons.rounded.PhoneIphone
import androidx.compose.material.icons.rounded.Settings
import androidx.compose.material.icons.rounded.CleaningServices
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
import androidx.compose.ui.input.nestedscroll.nestedScroll
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.berry.iparuntime.ui.AppAuditSheet
import com.berry.iparuntime.ui.AppAuditUiData
import com.berry.iparuntime.ui.BerryMaterialTheme
import com.berry.iparuntime.ui.RuntimeDiagnosticsSheet

object BirNative {
    val loaded: Boolean = runCatching { System.loadLibrary("bir_android"); true }.getOrDefault(false)
    @JvmStatic external fun version(): String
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
    @JvmStatic external fun listApps(baseDir: String, spaceId: String): String
    @JvmStatic external fun clearAppData(baseDir: String, spaceId: String, bundleId: String): Boolean
    @JvmStatic external fun uninstallApp(baseDir: String, spaceId: String, bundleId: String): Boolean
    @JvmStatic external fun auditMachO(path: String): String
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
 * 遵循 docs/ui-design.md 规范；所有 .ipa 解析、安装与执行全部交由 C++20 `core/`（BirNative）完成。
 */
class MainActivity : ComponentActivity() {
    private val io = Executors.newSingleThreadExecutor()
    private var activeSpaceIdState by mutableStateOf("default")
    private var appsState by mutableStateOf<List<AppUiItem>>(emptyList())

    private val pickIpa = registerForActivityResult(ActivityResultContracts.OpenDocument()) { uri ->
        if (uri != null) handleImportIpa(uri)
    }

    private val pickBase = registerForActivityResult(ActivityResultContracts.OpenDocument()) { uri ->
        if (uri != null) {
            Toast.makeText(this, "iOS base queued for space $activeSpaceIdState", Toast.LENGTH_SHORT).show()
        }
    }

    private fun reloadApps(spaceId: String) {
        if (!BirNative.loaded) { appsState = emptyList(); return }
        val raw = BirNative.listApps(filesDir.absolutePath, spaceId)
        appsState = raw.lineSequence().filter { it.isNotBlank() }.mapNotNull { line ->
            val p = line.split('|')
            if (p.size >= 5) AppUiItem(p[0], p[1], p[2], p[3], p[4], p.getOrElse(5) { "" }) else null
        }.toList()
    }

    private fun handleImportIpa(uri: Uri) {
        val sid = activeSpaceIdState
        io.execute {
            val tmp = File(cacheDir, "import-${System.currentTimeMillis()}.ipa")
            val msg = try {
                contentResolver.openInputStream(uri)?.use { inp -> tmp.outputStream().use { inp.copyTo(it, 65536) } }
                if (BirNative.loaded) BirNative.installIpa(filesDir.absolutePath, sid, tmp.absolutePath) else "ERR|native unavailable"
            } catch (t: Throwable) {
                "ERR|${t.message}"
            } finally {
                tmp.delete()
            }
            runOnUiThread {
                if (msg.startsWith("OK|")) {
                    reloadApps(sid)
                    Toast.makeText(this, "Installed ${msg.split('|').getOrNull(2) ?: "IPA"}", Toast.LENGTH_SHORT).show()
                } else {
                    Toast.makeText(this, msg.removePrefix("ERR|"), Toast.LENGTH_LONG).show()
                }
            }
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        enableEdgeToEdge()
        reloadApps(activeSpaceIdState)

        val coreVersion = if (BirNative.loaded) BirNative.version() else "1.2.0-ios-wine"
        val gpuName = if (BirNative.loaded) {
            runCatching { BirNative.gpuName() }.getOrDefault("Vulkan / Software")
        } else {
            "Vulkan / Software"
        }
        val defaultLabel = getString(R.string.default_space)

        setContent {
            BerryMaterialTheme {
                SpaceHomeScreen(
                    coreVersion = coreVersion,
                    gpuName = gpuName,
                    initialSpaces = remember { listOf(SpaceUiItem("default", defaultLabel)) },
                    apps = appsState,
                    onSpaceChanged = { sid -> activeSpaceIdState = sid; reloadApps(sid) },
                    onImportIpa = { pickIpa.launch(arrayOf("*/*")) },
                    onImportBase = { pickBase.launch(arrayOf("*/*")) },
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
}

@OptIn(ExperimentalMaterial3Api::class, ExperimentalFoundationApi::class)
@Composable
private fun SpaceHomeScreen(
    coreVersion: String,
    gpuName: String,
    initialSpaces: List<SpaceUiItem>,
    apps: List<AppUiItem>,
    onSpaceChanged: (String) -> Unit,
    onImportIpa: () -> Unit,
    onImportBase: () -> Unit,
    onClearAppData: (AppUiItem, String) -> Unit,
    onUninstallApp: (AppUiItem, String) -> Unit,
    onLaunchApp: (AppUiItem, String) -> Unit,
) {
    val scrollBehavior = TopAppBarDefaults.exitUntilCollapsedScrollBehavior()
    val context = LocalContext.current
    var spaces by remember { mutableStateOf(initialSpaces) }
    var activeSpaceId by remember { mutableStateOf(initialSpaces.first().id) }
    var showSettingsSheet by remember { mutableStateOf(false) }
    var stubMissingEnabled by remember { mutableStateOf(false) }
    var managingApp by remember { mutableStateOf<AppUiItem?>(null) }
    var auditData by remember { mutableStateOf<AppAuditUiData?>(null) }

    Scaffold(
        modifier = Modifier.nestedScroll(scrollBehavior.nestedScrollConnection),
        containerColor = MaterialTheme.colorScheme.surface,
        topBar = {
            LargeTopAppBar(
                title = {
                    Column {
                        Text(
                            text = stringResource(R.string.app_name),
                            fontWeight = FontWeight.SemiBold,
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                        )
                    }
                },
                actions = {
                    IconButton(onClick = { showSettingsSheet = true }) {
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
            // M3 Tonal 运行时状态概览卡片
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
                            .clip(CircleShape)
                            .background(MaterialTheme.colorScheme.primaryContainer),
                    ) {
                        Icon(
                            Icons.Rounded.Memory,
                            contentDescription = null,
                            tint = MaterialTheme.colorScheme.onPrimaryContainer,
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
                        val ns = SpaceUiItem("space-$idx", "Space $idx")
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

    // M3 Expressive 运行时诊断与 Wine Relay Inspector ModalBottomSheet
    if (showSettingsSheet) {
        RuntimeDiagnosticsSheet(
            coreVersion = coreVersion,
            gpuName = gpuName,
            stubMissingEnabled = stubMissingEnabled,
            onToggleStubMissing = { enabled ->
                stubMissingEnabled = enabled
                if (BirNative.loaded) BirNative.setStubMissing(enabled)
            },
            onImportBase = onImportBase,
            onDismiss = { showSettingsSheet = false },
        )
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
                    Text("Audit Compatibility")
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
