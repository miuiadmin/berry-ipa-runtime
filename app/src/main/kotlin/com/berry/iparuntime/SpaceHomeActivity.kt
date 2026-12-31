package com.berry.iparuntime

import android.content.Intent
import android.graphics.Bitmap
import android.net.Uri
import android.os.Bundle
import android.widget.Toast
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.ExperimentalFoundationApi
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.combinedClickable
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
import androidx.compose.foundation.lazy.grid.GridCells
import androidx.compose.foundation.lazy.grid.LazyVerticalGrid
import androidx.compose.foundation.lazy.grid.items
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Button
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.berry.iparuntime.shared.InstalledIpaRecord
import com.berry.iparuntime.shared.VirtualSpace
import java.util.concurrent.Executors

class SpaceHomeActivity : ComponentActivity() {
    private val io = Executors.newSingleThreadExecutor()
    private var spacesState by mutableStateOf<List<VirtualSpace>>(emptyList())
    private var currentSpaceId by mutableStateOf("default")
    private var appsState by mutableStateOf<List<InstalledIpaRecord>>(emptyList())
    private var iconsState by mutableStateOf<Map<String, Bitmap>>(emptyMap())
    private var busyText by mutableStateOf<String?>(null)

    private val pickIpa = registerForActivityResult(ActivityResultContracts.OpenDocument()) { uri ->
        if (uri != null) importIpa(uri)
    }

    private val pickBase = registerForActivityResult(ActivityResultContracts.OpenDocument()) { uri ->
        if (uri != null) importBase(uri)
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        enableEdgeToEdge()
        refresh()
        if (intent?.action == Intent.ACTION_VIEW && intent.data != null) importIpa(intent.data!!)

        setContent {
            BerryIpaTheme {
                SpaceDesktop(
                    spaces = spacesState,
                    currentSpaceId = currentSpaceId,
                    apps = appsState,
                    icons = iconsState,
                    busyText = busyText,
                    gpuBackend = remember { if (NativeBridge.loaded) NativeBridge.nativeProbeGpuBackend() else "unavailable" },
                    onSelectSpace = { currentSpaceId = it; refresh() },
                    onCreateSpace = { name ->
                        val id = "space-${System.currentTimeMillis() % 100000}"
                        RuntimeManager.store(this).createSpace(id, name, currentSpaceId)
                        currentSpaceId = id
                        refresh()
                    },
                    onPickIpa = { pickIpa.launch(arrayOf("*/*")) },
                    onImportBase = { pickBase.launch(arrayOf("*/*")) },
                    onLaunch = { app ->
                        startActivity(
                            Intent(this, AppSessionActivity::class.java).apply {
                                putExtra(AppSessionActivity.EXTRA_SPACE_ID, currentSpaceId)
                                putExtra(AppSessionActivity.EXTRA_BUNDLE_ID, app.bundleId)
                                putExtra(AppSessionActivity.EXTRA_LABEL, app.label)
                            },
                        )
                    },
                    onClearData = { app ->
                        RuntimeManager.store(this).clearAppData(currentSpaceId, app)
                        refresh()
                    },
                    onUninstall = { app ->
                        RuntimeManager.store(this).uninstallApp(currentSpaceId, app)
                        refresh()
                    },
                )
            }
        }
    }

    private fun refresh() {
        val st = RuntimeManager.store(this)
        spacesState = st.listSpaces()
        val apps = st.listInstalledApps(currentSpaceId)
        appsState = apps
        iconsState = apps.mapNotNull { a ->
            RuntimeManager.loadAppIcon(this, currentSpaceId, a.bundleId)?.let { a.bundleId to it }
        }.toMap()
    }

    private fun importIpa(uri: Uri) {
        val name = RuntimeManager.queryDisplayName(this, uri)
        busyText = getString(R.string.importing_ipa, name)
        val sid = currentSpaceId
        io.execute {
            val res = runCatching { RuntimeManager.importIpaFromUri(this, sid, uri) }
            runOnUiThread {
                busyText = null
                res.onSuccess { rec ->
                    refresh()
                    Toast.makeText(this, getString(R.string.install_ok, rec.label), Toast.LENGTH_SHORT).show()
                }.onFailure { err ->
                    Toast.makeText(this, getString(R.string.install_err, err.message ?: "$err"), Toast.LENGTH_LONG).show()
                }
            }
        }
    }

    private fun importBase(uri: Uri) {
        val name = RuntimeManager.queryDisplayName(this, uri)
        busyText = getString(R.string.importing_ipa, name)
        val sid = currentSpaceId
        io.execute {
            val res = runCatching { RuntimeManager.importOptionalBaseFromUri(this, sid, uri) }
            runOnUiThread {
                busyText = null
                res.onSuccess { n ->
                    Toast.makeText(this, "Imported $n files into $sid", Toast.LENGTH_SHORT).show()
                }.onFailure { err ->
                    Toast.makeText(this, getString(R.string.install_err, err.message ?: "$err"), Toast.LENGTH_LONG).show()
                }
            }
        }
    }
}

@OptIn(ExperimentalFoundationApi::class)
@Composable
private fun SpaceDesktop(
    spaces: List<VirtualSpace>,
    currentSpaceId: String,
    apps: List<InstalledIpaRecord>,
    icons: Map<String, Bitmap>,
    busyText: String?,
    gpuBackend: String,
    onSelectSpace: (String) -> Unit,
    onCreateSpace: (String) -> Unit,
    onPickIpa: () -> Unit,
    onImportBase: () -> Unit,
    onLaunch: (InstalledIpaRecord) -> Unit,
    onClearData: (InstalledIpaRecord) -> Unit,
    onUninstall: (InstalledIpaRecord) -> Unit,
) {
    var showSpaces by remember { mutableStateOf(false) }
    var showNewSpace by remember { mutableStateOf(false) }
    var showSettings by remember { mutableStateOf(false) }
    var manageApp by remember { mutableStateOf<InstalledIpaRecord?>(null) }

    Scaffold(containerColor = MaterialTheme.colorScheme.background) { pad ->
        Column(Modifier.fillMaxSize().padding(pad).padding(horizontal = 20.dp)) {
            Spacer(Modifier.height(14.dp))
            Row(Modifier.fillMaxWidth(), verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.SpaceBetween) {
                Column {
                    Text(stringResource(R.string.app_name), style = MaterialTheme.typography.titleLarge, fontWeight = FontWeight.Bold)
                    Text("iOS Wine · $gpuBackend · ${apps.size} apps", style = MaterialTheme.typography.bodySmall)
                }
                Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                    Surface(
                        shape = RoundedCornerShape(18.dp),
                        color = MaterialTheme.colorScheme.primaryContainer,
                        modifier = Modifier.clickable { showSpaces = true },
                    ) {
                        val cur = spaces.firstOrNull { it.id == currentSpaceId }?.name ?: stringResource(R.string.default_space)
                        Text("$cur ▾", modifier = Modifier.padding(horizontal = 12.dp, vertical = 8.dp), style = MaterialTheme.typography.labelMedium)
                    }
                    OutlinedButton(onClick = { showSettings = true }, shape = RoundedCornerShape(18.dp), contentPadding = PaddingValues(horizontal = 12.dp, vertical = 6.dp)) {
                        Text("⚙")
                    }
                }
            }

            if (busyText != null) {
                Spacer(Modifier.height(10.dp))
                Text(busyText, style = MaterialTheme.typography.bodySmall, color = MaterialTheme.colorScheme.primary)
            }

            Spacer(Modifier.height(20.dp))
            LazyVerticalGrid(
                columns = GridCells.Fixed(4),
                horizontalArrangement = Arrangement.spacedBy(12.dp),
                verticalArrangement = Arrangement.spacedBy(18.dp),
                modifier = Modifier.weight(1f),
            ) {
                items(apps, key = { it.bundleId }) { app ->
                    Column(
                        horizontalAlignment = Alignment.CenterHorizontally,
                        modifier = Modifier.combinedClickable(
                            onClick = { onLaunch(app) },
                            onLongClick = { manageApp = app },
                        ),
                    ) {
                        val bmp = icons[app.bundleId]
                        Box(
                            contentAlignment = Alignment.Center,
                            modifier = Modifier.size(62.dp).clip(RoundedCornerShape(16.dp)).background(MaterialTheme.colorScheme.surfaceVariant),
                        ) {
                            if (bmp != null) {
                                Image(bmp.asImageBitmap(), contentDescription = app.label, modifier = Modifier.fillMaxSize())
                            } else {
                                Text(app.label.take(1).uppercase(), style = MaterialTheme.typography.titleLarge, fontWeight = FontWeight.Bold)
                            }
                        }
                        Spacer(Modifier.height(6.dp))
                        Text(app.label, maxLines = 1, overflow = TextOverflow.Ellipsis, style = MaterialTheme.typography.labelSmall, textAlign = TextAlign.Center)
                    }
                }
                item(key = "__add__") {
                    Column(horizontalAlignment = Alignment.CenterHorizontally, modifier = Modifier.clickable { onPickIpa() }) {
                        Box(
                            contentAlignment = Alignment.Center,
                            modifier = Modifier.size(62.dp).clip(RoundedCornerShape(16.dp)).background(MaterialTheme.colorScheme.primaryContainer),
                        ) {
                            Text("+", style = MaterialTheme.typography.headlineMedium, color = MaterialTheme.colorScheme.primary)
                        }
                        Spacer(Modifier.height(6.dp))
                        Text(stringResource(R.string.add_ipa), maxLines = 1, style = MaterialTheme.typography.labelSmall)
                    }
                }
            }
        }
    }

    if (showSpaces) {
        AlertDialog(
            onDismissRequest = { showSpaces = false },
            title = { Text(stringResource(R.string.default_space)) },
            text = {
                Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                    for (sp in spaces) {
                        OutlinedButton(onClick = { showSpaces = false; onSelectSpace(sp.id) }, modifier = Modifier.fillMaxWidth()) {
                            Text(sp.name)
                        }
                    }
                    Button(onClick = { showSpaces = false; showNewSpace = true }, modifier = Modifier.fillMaxWidth()) {
                        Text(stringResource(R.string.new_space))
                    }
                }
            },
            confirmButton = { TextButton(onClick = { showSpaces = false }) { Text(stringResource(R.string.close)) } },
        )
    }

    if (showNewSpace) {
        var name by remember { mutableStateOf("") }
        AlertDialog(
            onDismissRequest = { showNewSpace = false },
            title = { Text(stringResource(R.string.new_space)) },
            text = { OutlinedTextField(value = name, onValueChange = { name = it }, label = { Text(stringResource(R.string.space_name)) }) },
            confirmButton = {
                TextButton(onClick = { if (name.isNotBlank()) { onCreateSpace(name.trim()); showNewSpace = false } }) {
                    Text(stringResource(R.string.create))
                }
            },
            dismissButton = { TextButton(onClick = { showNewSpace = false }) { Text(stringResource(R.string.cancel)) } },
        )
    }

    if (showSettings) {
        AlertDialog(
            onDismissRequest = { showSettings = false },
            title = { Text(stringResource(R.string.settings_title)) },
            text = {
                Column(verticalArrangement = Arrangement.spacedBy(10.dp)) {
                    Text("Engine: Clean-room iOS Wine (ARM64 Mach-O + ObjC 2.0 + UIKit)", style = MaterialTheme.typography.bodySmall)
                    Text("GPU: $gpuBackend", style = MaterialTheme.typography.bodySmall)
                    Button(onClick = { showSettings = false; onImportBase() }, modifier = Modifier.fillMaxWidth()) {
                        Text(stringResource(R.string.import_ipsw_base))
                    }
                }
            },
            confirmButton = { TextButton(onClick = { showSettings = false }) { Text(stringResource(R.string.close)) } },
        )
    }

    manageApp?.let { app ->
        AlertDialog(
            onDismissRequest = { manageApp = null },
            title = { Text(app.label) },
            text = {
                Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                    Text("${app.bundleId} · v${app.versionName} (iOS ${app.minIosVersion}+)", style = MaterialTheme.typography.bodySmall)
                    OutlinedButton(onClick = { onClearData(app); manageApp = null }, modifier = Modifier.fillMaxWidth()) {
                        Text(stringResource(R.string.clear_data))
                    }
                    Button(onClick = { onUninstall(app); manageApp = null }, modifier = Modifier.fillMaxWidth()) {
                        Text(stringResource(R.string.uninstall))
                    }
                }
            },
            confirmButton = { TextButton(onClick = { manageApp = null }) { Text(stringResource(R.string.close)) } },
        )
    }
}
