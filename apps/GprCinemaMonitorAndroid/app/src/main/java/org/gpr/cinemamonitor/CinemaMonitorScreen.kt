// SPDX-License-Identifier: Apache-2.0 OR MIT
package org.gpr.cinemamonitor

import android.content.Intent
import android.graphics.Bitmap
import android.net.Uri
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.gestures.detectTapGestures
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Text
import androidx.compose.runtime.*
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.ColorFilter
import androidx.compose.ui.graphics.Path
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.withContext
import kotlin.math.cos
import kotlin.math.max
import kotlin.math.min
import kotlin.math.roundToInt
import kotlin.math.sin

private val AccentOrange = Color(0xFFF97316)
private val GlassBg = Color(0xCC080A0E)
private val BorderSubtle = Color(0x28FFFFFF)

@Composable
fun CinemaMonitorScreen(client: CameraClient) {
    val context = LocalContext.current
    val baseUrl by client.baseUrl.collectAsState()
    val discovered by client.discovered.collectAsState()
    val isScanning by client.isScanning.collectAsState()
    val status by client.status.collectAsState()
    val frame by client.frame.collectAsState()
    val takes by client.takes.collectAsState()

    var activeDrawer by remember { mutableStateOf("") }
    var scopeMode by remember { mutableStateOf(ScopeMode.SIMPLE_2D) }
    var expandScope by remember { mutableStateOf(false) }
    var aspectGuide by remember { mutableStateOf(AspectGuide.SCOPE_239) }
    var showThirds by remember { mutableStateOf(false) }
    var showCrosshair by remember { mutableStateOf(false) }
    var showCleanHud by remember { mutableStateOf(false) }
    var selectedLook by remember { mutableStateOf(FilmLook.builtInPacks[0]) }
    var lookBypass by remember { mutableStateOf(false) }
    var manualIp by remember { mutableStateOf("gpr-pi.local:8080") }
    var toastMsg by remember { mutableStateOf<String?>(null) }
    var lastEttrHint by remember { mutableStateOf("") }

    var scopeBitmap by remember { mutableStateOf<Bitmap?>(null) }
    var liveMetrics by remember { mutableStateOf(ExposureMetrics()) }

    // Toast auto-dismiss
    LaunchedEffect(toastMsg) {
        if (toastMsg != null) {
            delay(2400)
            toastMsg = null
        }
    }

    // Show ETTR hint from Pi when updated
    LaunchedEffect(status?.ettrHint) {
        val h = status?.ettrHint.orEmpty()
        if (h.isNotEmpty() && h != lastEttrHint) {
            lastEttrHint = h
            toastMsg = h
        }
    }

    // Throttled background scope rasterizer — ONLY runs when scopeMode != SIMPLE_2D!
    LaunchedEffect(frame, scopeMode) {
        val f = frame ?: return@LaunchedEffect
        if (!scopeMode.needsPixelRaster) {
            scopeBitmap = null
            return@LaunchedEffect
        }
        val (bmp, m) = withContext(Dispatchers.Default) { ScopeRasterizer.render(f, scopeMode) }
        scopeBitmap = bmp
        liveMetrics = m
    }

    val metrics = if (scopeMode.needsPixelRaster && scopeBitmap != null) liveMetrics else ExposureMetrics.fromStatus(status)
    val isRec = status?.recording == true

    Box(
        modifier = Modifier
            .fillMaxSize()
            .background(Color.Black)
            .pointerInput(activeDrawer, status?.focusZoom) {
                detectTapGestures(
                    onDoubleTap = {
                        client.sendControl(listOf("zoom" to if (status?.focusZoom == true) "0" else "1"))
                    },
                    onTap = {
                        if (activeDrawer.isNotEmpty()) activeDrawer = ""
                    }
                )
            }
    ) {
        // 1. Full-Bleed Live Cinema Viewfinder or Calm Discovery Empty State
        val curFrame = frame
        if (curFrame != null) {
            val cf = if (!lookBypass) selectedLook.matrix?.let { ColorFilter.colorMatrix(it) } else null
            Image(
                bitmap = curFrame.asImageBitmap(),
                contentDescription = "Live Viewfinder",
                contentScale = ContentScale.Fit,
                colorFilter = cf,
                modifier = Modifier.fillMaxSize()
            )
            // Aspect Ratio Guides + Independent Thirds & Crosshair
            if (aspectGuide.ratio != null || showThirds || showCrosshair) {
                AspectGuidesOverlay(
                    videoAspect = curFrame.width.toFloat() / max(1, curFrame.height),
                    guideRatio = aspectGuide.ratio,
                    showThirds = showThirds,
                    showCrosshair = showCrosshair
                )
            }
        } else {
            // Calm Auto-Discovery Empty State (Manual IP tucked in Settings)
            Column(
                modifier = Modifier.align(Alignment.Center).padding(24.dp),
                horizontalAlignment = Alignment.CenterHorizontally,
                verticalArrangement = Arrangement.spacedBy(12.dp)
            ) {
                Text(
                    if (isScanning) "SEARCHING FOR CINEMA CAMERA…" else "NO CAMERA CONNECTED",
                    color = Color.White,
                    fontFamily = FontFamily.Monospace,
                    fontWeight = FontWeight.Bold,
                    fontSize = 15.sp
                )
                Text(
                    "Connect via USB-C or join your Pi 5 local Wi-Fi network.",
                    color = Color(0x99FFFFFF),
                    fontSize = 12.sp
                )
                discovered.forEach { cam ->
                    Row(
                        modifier = Modifier
                            .clip(RoundedCornerShape(10.dp))
                            .background(Color(0x18FFFFFF))
                            .clickable { client.connect(cam.baseUrl) }
                            .padding(horizontal = 14.dp, vertical = 10.dp),
                        horizontalArrangement = Arrangement.spacedBy(12.dp),
                        verticalAlignment = Alignment.CenterVertically
                    ) {
                        Text("${cam.name} (${cam.transport})", color = Color.White, fontFamily = FontFamily.Monospace, fontSize = 12.sp)
                        Text("CONNECT", color = Color.Black, fontFamily = FontFamily.Monospace, fontWeight = FontWeight.Bold, fontSize = 10.sp,
                            modifier = Modifier.clip(RoundedCornerShape(99.dp)).background(AccentOrange).padding(horizontal = 10.dp, vertical = 4.dp))
                    }
                }
                PillButton("MANUAL IP / SETTINGS", selected = activeDrawer == "settings") {
                    activeDrawer = if (activeDrawer == "settings") "" else "settings"
                }
            }
        }

        // 2. Pro Red Recording Tally Border
        if (isRec) {
            Box(
                modifier = Modifier
                    .fillMaxSize()
                    .border(4.dp, Color(0xFFEF4444), RoundedCornerShape(4.dp))
            )
        }

        // 3. 1:1 Zoom Badge & HUD Toast
        if (status?.focusZoom == true) {
            Text(
                "1:1 RAW FOCUS ZOOM",
                color = Color.Black,
                fontFamily = FontFamily.Monospace,
                fontWeight = FontWeight.ExtraBold,
                fontSize = 10.sp,
                modifier = Modifier
                    .align(Alignment.TopStart)
                    .padding(start = 14.dp, top = 58.dp)
                    .clip(RoundedCornerShape(99.dp))
                    .background(Color(0xFFFACC15))
                    .padding(horizontal = 10.dp, vertical = 4.dp)
            )
        }
        toastMsg?.let { msg ->
            Text(
                msg,
                color = Color.White,
                fontFamily = FontFamily.Monospace,
                fontWeight = FontWeight.Bold,
                fontSize = 11.sp,
                modifier = Modifier
                    .align(Alignment.TopCenter)
                    .padding(top = 60.dp)
                    .clip(RoundedCornerShape(99.dp))
                    .background(Color(0xEA0C0E12))
                    .border(1.dp, AccentOrange, RoundedCornerShape(99.dp))
                    .padding(horizontal = 14.dp, vertical = 6.dp)
            )
        }

        // 4. Clean Feed Restore Button
        if (showCleanHud) {
            Text(
                "SHOW HUD",
                color = Color.White,
                fontFamily = FontFamily.Monospace,
                fontWeight = FontWeight.Bold,
                fontSize = 10.sp,
                modifier = Modifier
                    .align(Alignment.TopEnd)
                    .padding(12.dp)
                    .clip(RoundedCornerShape(99.dp))
                    .background(GlassBg)
                    .border(1.dp, BorderSubtle, RoundedCornerShape(99.dp))
                    .clickable { showCleanHud = false }
                    .padding(horizontal = 10.dp, vertical = 6.dp)
            )
        }

        // 5. Full Blackmagic Edge HUD
        if (!showCleanHud) {
            // Top Telemetry Strip
            Row(
                modifier = Modifier
                    .align(Alignment.TopCenter)
                    .fillMaxWidth()
                    .padding(horizontal = 10.dp, vertical = 8.dp)
                    .clip(RoundedCornerShape(12.dp))
                    .background(GlassBg)
                    .border(1.dp, BorderSubtle, RoundedCornerShape(12.dp))
                    .horizontalScroll(rememberScrollState())
                    .padding(horizontal = 8.dp, vertical = 5.dp),
                horizontalArrangement = Arrangement.spacedBy(6.dp),
                verticalAlignment = Alignment.CenterVertically
            ) {
                TopPill("RES", "${status?.width ?: 2028}×${status?.height ?: 1520}", activeDrawer == "res") {
                    activeDrawer = if (activeDrawer == "res") "" else "res"
                }
                TopPill("FPS", "${status?.fps ?: 24}", activeDrawer == "fps") {
                    activeDrawer = if (activeDrawer == "fps") "" else "fps"
                }
                TopPill("SHUTTER", status?.shutterLabel ?: "AUTO", activeDrawer == "shutter") {
                    activeDrawer = if (activeDrawer == "shutter") "" else "shutter"
                }
                TopPill("ISO", "${status?.isoEstimate ?: 100}", activeDrawer == "iso") {
                    activeDrawer = if (activeDrawer == "iso") "" else "iso"
                }
                TopPill("WB", "${status?.colourTemperatureK ?: 5000}K", activeDrawer == "wb") {
                    activeDrawer = if (activeDrawer == "wb") "" else "wb"
                }
                TopPill("LENS", status?.lens ?: "16mm f/1.4", activeDrawer == "lens") {
                    activeDrawer = if (activeDrawer == "lens") "" else "lens"
                }
                TopPill("RAW", status?.codec ?: "AN03", activeDrawer == "codec") {
                    activeDrawer = if (activeDrawer == "codec") "" else "codec"
                }
                Spacer(Modifier.width(6.dp))
                Text(
                    status?.timecode() ?: "00:00:00:00",
                    color = if (isRec) Color(0xFFFCA5A5) else Color.White,
                    fontFamily = FontFamily.Monospace,
                    fontWeight = FontWeight.ExtraBold,
                    fontSize = 12.sp,
                    modifier = Modifier
                        .clip(RoundedCornerShape(7.dp))
                        .background(if (isRec) Color(0x3DEF4444) else Color(0x10FFFFFF))
                        .padding(horizontal = 8.dp, vertical = 5.dp)
                )
                Text(
                    "%.1fGB · %dm".format(status?.diskFreeGb ?: 0.0, (status?.estMinutesRemaining ?: 0.0).roundToInt()),
                    color = Color(0x99FFFFFF),
                    fontFamily = FontFamily.Monospace,
                    fontWeight = FontWeight.Bold,
                    fontSize = 10.sp
                )
                TopPill("NET", if (baseUrl != null) "ON" else "IP", activeDrawer == "settings") {
                    activeDrawer = if (activeDrawer == "settings") "" else "settings"
                }
            }

            // Right Blackmagic Transport Rail
            Column(
                modifier = Modifier
                    .align(Alignment.CenterEnd)
                    .padding(end = 10.dp)
                    .clip(RoundedCornerShape(16.dp))
                    .background(GlassBg)
                    .border(1.dp, BorderSubtle, RoundedCornerShape(16.dp))
                    .padding(horizontal = 7.dp, vertical = 10.dp),
                horizontalAlignment = Alignment.CenterHorizontally,
                verticalArrangement = Arrangement.spacedBy(9.dp)
            ) {
                Box(
                    modifier = Modifier
                        .size(54.dp)
                        .clip(CircleShape)
                        .border(3.dp, Color(0xE0FFFFFF), CircleShape)
                        .clickable { client.sendControl(listOf("action" to if (isRec) "stop" else "start")) },
                    contentAlignment = Alignment.Center
                ) {
                    Box(
                        modifier = Modifier
                            .size(if (isRec) 22.dp else 38.dp)
                            .clip(if (isRec) RoundedCornerShape(5.dp) else CircleShape)
                            .background(Color(0xFFEF4444))
                    )
                }
                RailButton("1:1", status?.focusZoom == true) {
                    client.sendControl(listOf("zoom" to if (status?.focusZoom == true) "0" else "1"))
                }
                RailButton(if (lookBypass) "OFF" else selectedLook.badge, activeDrawer == "look" || (!lookBypass && selectedLook.id != "filmic")) {
                    activeDrawer = if (activeDrawer == "look") "" else "look"
                }
                RailButton("REC:${takes.size}", activeDrawer == "takes") {
                    client.refreshTakes()
                    activeDrawer = if (activeDrawer == "takes") "" else "takes"
                }
                RailButton("HUD", false) { showCleanHud = true }
            }

            // Bottom Floating Scope & Assist Dock
            Row(
                modifier = Modifier
                    .align(Alignment.BottomStart)
                    .padding(start = 10.dp, bottom = 10.dp, end = 78.dp),
                verticalAlignment = Alignment.Bottom,
                horizontalArrangement = Arrangement.spacedBy(8.dp)
            ) {
                // Scope Container
                Column(
                    modifier = Modifier
                        .clip(RoundedCornerShape(10.dp))
                        .background(Color(0xDC06080C))
                        .border(1.dp, BorderSubtle, RoundedCornerShape(10.dp))
                        .padding(7.dp),
                    verticalArrangement = Arrangement.spacedBy(4.dp)
                ) {
                    Row(
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(3.dp)
                    ) {
                        ScopeMode.entries.forEach { m ->
                            Text(
                                m.label,
                                color = if (scopeMode == m) Color.Black else Color(0xB0FFFFFF),
                                fontFamily = FontFamily.Monospace,
                                fontWeight = FontWeight.Bold,
                                fontSize = 8.sp,
                                modifier = Modifier
                                    .clip(RoundedCornerShape(4.dp))
                                    .background(if (scopeMode == m) AccentOrange else Color(0x16FFFFFF))
                                    .clickable { scopeMode = m }
                                    .padding(horizontal = 5.dp, vertical = 2.dp)
                            )
                        }
                        Spacer(Modifier.width(4.dp))
                        val clipText = when {
                            metrics.clipPct > 0.2 -> "CLIP %.1f%%".format(metrics.clipPct)
                            metrics.crushPct > 1.5 -> "BLK %.1f%%".format(metrics.crushPct)
                            else -> "OK"
                        }
                        val clipCol = when {
                            metrics.clipPct > 0.2 -> Color(0xFFEF4444)
                            metrics.crushPct > 1.5 -> Color(0xFF22D3EE)
                            else -> Color(0xFF22C55E)
                        }
                        Text(clipText, color = clipCol, fontFamily = FontFamily.Monospace, fontWeight = FontWeight.Bold, fontSize = 8.sp)
                        Text(
                            if (expandScope) "⤡" else "⤢",
                            color = Color.White,
                            fontSize = 10.sp,
                            modifier = Modifier
                                .padding(start = 4.dp)
                                .clickable { expandScope = !expandScope }
                        )
                    }
                    ScopeView(
                        status = status,
                        scopeBitmap = scopeBitmap,
                        metrics = metrics,
                        mode = scopeMode,
                        modifier = Modifier
                            .size(width = if (expandScope) 340.dp else 210.dp, height = if (expandScope) 142.dp else 72.dp)
                            .clickable { scopeMode = scopeMode.next() }
                    )
                }

                // Assist Pills
                Row(
                    modifier = Modifier.horizontalScroll(rememberScrollState()),
                    horizontalArrangement = Arrangement.spacedBy(5.dp)
                ) {
                    PillButton("PEAK", status?.peaking == true) {
                        client.sendControl(listOf("peaking" to if (status?.peaking == true) "0" else "1"))
                    }
                    PillButton("FALSE", status?.falseColor == true) {
                        client.sendControl(listOf("false_color" to if (status?.falseColor == true) "0" else "1"))
                    }
                    PillButton("ZEBRA", status?.zebras == true) {
                        client.sendControl(listOf("zebras" to if (status?.zebras == true) "0" else "1"))
                    }
                    PillButton("ETTR", status?.ettr == true) {
                        client.sendControl(listOf("ettr" to "lock"))
                        toastMsg = "METERING 12-BIT RAW ETTR…"
                    }
                    PillButton(if (aspectGuide == AspectGuide.OFF) "GUIDE" else aspectGuide.label, aspectGuide != AspectGuide.OFF) {
                        activeDrawer = if (activeDrawer == "guides") "" else "guides"
                    }
                }
            }

            // Contextual Drawer Overlay
            if (activeDrawer.isNotEmpty()) {
                Box(
                    modifier = Modifier
                        .align(Alignment.TopStart)
                        .padding(start = 12.dp, top = 58.dp, end = 78.dp)
                        .widthIn(max = 580.dp)
                        .clip(RoundedCornerShape(12.dp))
                        .background(Color(0xEE0A0C10))
                        .border(1.dp, BorderSubtle, RoundedCornerShape(12.dp))
                        .padding(12.dp)
                ) {
                    DrawerContent(
                        drawer = activeDrawer,
                        status = status,
                        takes = takes,
                        baseUrl = baseUrl,
                        selectedLook = selectedLook,
                        lookBypass = lookBypass,
                        aspectGuide = aspectGuide,
                        showThirds = showThirds,
                        showCrosshair = showCrosshair,
                        manualIp = manualIp,
                        onManualIpChange = { manualIp = it },
                        onConnectIp = { client.connect(it); activeDrawer = "" },
                        onControl = { client.sendControl(it) },
                        onSelectLook = {
                            selectedLook = it
                            lookBypass = false
                            client.sendControl(listOf("look" to it.id))
                        },
                        onToggleBypass = { lookBypass = !lookBypass },
                        onAspectChange = { aspectGuide = it },
                        onToggleThirds = { showThirds = !showThirds },
                        onToggleCrosshair = { showCrosshair = !showCrosshair },
                        onDownloadTake = { take ->
                            baseUrl?.let { b ->
                                val uri = Uri.parse("$b/download/${Uri.encode(take.name)}")
                                context.startActivity(Intent(Intent.ACTION_VIEW, uri))
                            }
                        },
                        onClose = { activeDrawer = "" }
                    )
                }
            }
        }
    }
}

@Composable
private fun TopPill(label: String, value: String, active: Boolean, onClick: () -> Unit) {
    Column(
        modifier = Modifier
            .clip(RoundedCornerShape(8.dp))
            .background(if (active) Color(0x38F97316) else Color(0x14FFFFFF))
            .border(1.dp, if (active) AccentOrange else Color(0x18FFFFFF), RoundedCornerShape(8.dp))
            .clickable(onClick = onClick)
            .padding(horizontal = 8.dp, vertical = 4.dp)
    ) {
        Text(label, color = if (active) AccentOrange else Color(0x8CFFFFFF), fontFamily = FontFamily.Monospace, fontWeight = FontWeight.Bold, fontSize = 7.sp)
        Text(value, color = if (active) AccentOrange else Color.White, fontFamily = FontFamily.Monospace, fontWeight = FontWeight.ExtraBold, fontSize = 11.sp)
    }
}

@Composable
private fun RailButton(label: String, active: Boolean, onClick: () -> Unit) {
    Box(
        modifier = Modifier
            .size(width = 44.dp, height = 34.dp)
            .clip(RoundedCornerShape(9.dp))
            .background(if (active) Color(0x33F97316) else Color(0x16FFFFFF))
            .border(1.dp, if (active) AccentOrange else Color.Transparent, RoundedCornerShape(9.dp))
            .clickable(onClick = onClick),
        contentAlignment = Alignment.Center
    ) {
        Text(label, color = if (active) AccentOrange else Color.White, fontFamily = FontFamily.Monospace, fontWeight = FontWeight.Bold, fontSize = 9.sp)
    }
}

@Composable
private fun PillButton(label: String, selected: Boolean = false, onClick: () -> Unit) {
    Text(
        label,
        color = if (selected) Color.Black else Color.White,
        fontFamily = FontFamily.Monospace,
        fontWeight = FontWeight.Bold,
        fontSize = 10.sp,
        modifier = Modifier
            .clip(RoundedCornerShape(99.dp))
            .background(if (selected) AccentOrange else Color(0xCC0A0C10))
            .border(1.dp, if (selected) AccentOrange else BorderSubtle, RoundedCornerShape(99.dp))
            .clickable(onClick = onClick)
            .padding(horizontal = 10.dp, vertical = 7.dp)
    )
}

@Composable
private fun AspectGuidesOverlay(
    videoAspect: Float,
    guideRatio: Float?,
    showThirds: Boolean,
    showCrosshair: Boolean
) {
    Canvas(modifier = Modifier.fillMaxSize()) {
        val ca = size.width / max(1f, size.height)
        val fw = if (videoAspect > ca) size.width else size.height * videoAspect
        val fh = if (videoAspect > ca) size.width / videoAspect else size.height
        val fx = (size.width - fw) / 2f
        val fy = (size.height - fh) / 2f

        var gx = fx; var gy = fy; var gw = fw; var gh = fh
        if (guideRatio != null) {
            if (guideRatio > videoAspect) {
                gh = fw / guideRatio
                gy = fy + (fh - gh) / 2f
            } else {
                gw = fh * guideRatio
                gx = fx + (fw - gw) / 2f
            }
            val matte = Color(0x8C000000)
            drawRect(matte, Offset(0f, 0f), Size(size.width, gy))
            drawRect(matte, Offset(0f, gy + gh), Size(size.width, size.height - gy - gh))
            drawRect(matte, Offset(0f, gy), Size(gx, gh))
            drawRect(matte, Offset(gx + gw, gy), Size(size.width - gx - gw, gh))
            drawRect(Color(0x8CFFFFFF), Offset(gx, gy), Size(gw, gh), style = Stroke(width = 1.5f))
        }
        if (showThirds) {
            val col = Color(0x44FFFFFF)
            for (i in 1..2) {
                drawLine(col, Offset(gx + gw * i / 3f, gy), Offset(gx + gw * i / 3f, gy + gh), strokeWidth = 1f)
                drawLine(col, Offset(gx, gy + gh * i / 3f), Offset(gx + gw, gy + gh * i / 3f), strokeWidth = 1f)
            }
        }
        if (showCrosshair) {
            val mx = gx + gw / 2f; val my = gy + gh / 2f
            drawLine(Color(0x90FFFFFF), Offset(mx - 14f, my), Offset(mx + 14f, my), strokeWidth = 1.5f)
            drawLine(Color(0x90FFFFFF), Offset(mx, my - 14f), Offset(mx, my + 14f), strokeWidth = 1.5f)
        }
    }
}

@Composable
private fun ScopeView(
    status: CameraStatus?,
    scopeBitmap: Bitmap?,
    metrics: ExposureMetrics,
    mode: ScopeMode,
    modifier: Modifier = Modifier
) {
    Box(
        modifier = modifier
            .clip(RoundedCornerShape(6.dp))
            .background(Color(0xFF05070A))
            .border(1.dp, Color(0x20FFFFFF), RoundedCornerShape(6.dp))
    ) {
        if (mode.needsPixelRaster && scopeBitmap != null) {
            Image(
                bitmap = scopeBitmap.asImageBitmap(),
                contentDescription = mode.label,
                contentScale = ContentScale.FillBounds,
                modifier = Modifier.fillMaxSize()
            )
        }
        Canvas(modifier = Modifier.fillMaxSize()) {
            val w = size.width; val h = size.height
            if (mode == ScopeMode.VECTORSCOPE) {
                val cx = w / 2f; val cy = h / 2f; val r = min(w, h) * 0.45f
                drawCircle(Color(0x40FFFFFF), r, Offset(cx, cy), style = Stroke(1f))
                val ang = Math.toRadians(123.0)
                drawLine(Color(0x99F97316), Offset(cx, cy), Offset(cx + (cos(ang) * r).toFloat(), cy - (sin(ang) * r).toFloat()), strokeWidth = 1.5f)
                return@Canvas
            }
            // Zero-cost 2D Smooth Histogram
            if (mode == ScopeMode.SIMPLE_2D) {
                val hr = status?.histR; val hg = status?.histG; val hb = status?.histB
                if (hr != null && hg != null && hb != null && hr.size == 32) {
                    val ly = IntArray(32) { (hr[it] * 3 + hg[it] * 6 + hb[it]) / 10 }
                    val mx = max(1, max(ly.max(), max(hr.max(), max(hg.max(), hb.max())))).toFloat()
                    fun drawCurve(arr: IntArray, fill: Color, stroke: Color?) {
                        val p = Path()
                        p.moveTo(0f, h)
                        for (i in 0 until 32) {
                            val x = (i + 0.5f) / 32f * w
                            val y = h - (arr[i] / mx) * (h - 4f)
                            p.lineTo(x, y)
                        }
                        p.lineTo(w, h); p.close()
                        drawPath(p, fill)
                        if (stroke != null) drawPath(p, stroke, style = Stroke(1.6f))
                    }
                    drawCurve(ly, Color(0x38FFFFFF), null)
                    drawCurve(hr, Color(0x2EEF4444), Color(0xF0FF504A))
                    drawCurve(hg, Color(0x2E22C55E), Color(0xF048EB73))
                    drawCurve(hb, Color(0x2E3B82F6), Color(0xF0529EFF))
                }
            }
            // Graticule lines
            listOf(0.05f to Color(0x70EF4444), 0.25f to Color(0x24FFFFFF), 0.50f to Color(0x38FFFFFF), 0.75f to Color(0x24FFFFFF), 0.95f to Color(0x5522D3EE))
                .forEach { (f, col) -> drawLine(col, Offset(0f, h * f), Offset(w, h * f), strokeWidth = 1f) }
            if (mode == ScopeMode.SIMPLE_2D || mode == ScopeMode.FULL_HIST) {
                if (metrics.clipPct > 0.2) drawRect(Color(0xE0EF4444), Offset(w - 4f, 0f), Size(4f, h))
                if (metrics.crushPct > 1.5) drawRect(Color(0xD022D3EE), Offset(0f, 0f), Size(4f, h))
            }
        }
    }
}

@Composable
private fun DrawerContent(
    drawer: String,
    status: CameraStatus?,
    takes: List<RecordedTake>,
    baseUrl: String?,
    selectedLook: FilmLook,
    lookBypass: Boolean,
    aspectGuide: AspectGuide,
    showThirds: Boolean,
    showCrosshair: Boolean,
    manualIp: String,
    onManualIpChange: (String) -> Unit,
    onConnectIp: (String) -> Unit,
    onControl: (List<Pair<String, String>>) -> Unit,
    onSelectLook: (FilmLook) -> Unit,
    onToggleBypass: () -> Unit,
    onAspectChange: (AspectGuide) -> Unit,
    onToggleThirds: () -> Unit,
    onToggleCrosshair: () -> Unit,
    onDownloadTake: (RecordedTake) -> Unit,
    onClose: () -> Unit
) {
    Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
        Row(modifier = Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.SpaceBetween, verticalAlignment = Alignment.CenterVertically) {
            Text(drawer.uppercase(), color = Color(0x99FFFFFF), fontFamily = FontFamily.Monospace, fontWeight = FontWeight.Bold, fontSize = 10.sp)
            Text("✕", color = Color(0x99FFFFFF), fontSize = 14.sp, modifier = Modifier.clickable(onClick = onClose))
        }
        when (drawer) {
            "res" -> Row(Modifier.horizontalScroll(rememberScrollState()), horizontalArrangement = Arrangement.spacedBy(6.dp)) {
                listOf("2028×1520 Open Gate" to "2028x1520", "2028×1080 2K DCI" to "2028x1080", "4056×3040 12MP" to "4056x3040", "1332×990 High-FPS" to "1332x990").forEach { (l, v) ->
                    PillButton(l, "${status?.width}x${status?.height}" == v) { onControl(listOf("res" to v)); onClose() }
                }
            }
            "fps" -> Row(Modifier.horizontalScroll(rememberScrollState()), horizontalArrangement = Arrangement.spacedBy(6.dp)) {
                listOf(24, 25, 30, 48, 50, 60).forEach { f ->
                    PillButton("$f fps", status?.fps == f) { onControl(listOf("fps" to "$f")); onClose() }
                }
            }
            "shutter" -> Row(Modifier.horizontalScroll(rememberScrollState()), horizontalArrangement = Arrangement.spacedBy(6.dp)) {
                val fps = max(1, status?.fps ?: 24)
                listOf("AUTO" to 0, "180°" to (500_000 / fps), "172.8°" to ((172.8 / 360.0) * 1_000_000 / fps).roundToInt(), "144°" to ((144.0 / 360.0) * 1_000_000 / fps).roundToInt(), "90°" to (250_000 / fps), "360°" to (1_000_000 / fps - 500)).forEach { (l, us) ->
                    PillButton(l, false) { onControl(listOf("shutter_us" to "$us")); onClose() }
                }
            }
            "iso" -> Row(Modifier.horizontalScroll(rememberScrollState()), horizontalArrangement = Arrangement.spacedBy(6.dp)) {
                listOf(0, 100, 125, 160, 200, 250, 320, 400, 500, 640, 800, 1000, 1250, 1600).forEach { v ->
                    PillButton(if (v == 0) "AUTO" else "$v", v > 0 && kotlin.math.abs((status?.isoEstimate ?: 0) - v) < 12) {
                        onControl(listOf("gain" to if (v == 0) "0" else "%.2f".format(v / 100.0))); onClose()
                    }
                }
            }
            "wb" -> Row(Modifier.horizontalScroll(rememberScrollState()), horizontalArrangement = Arrangement.spacedBy(6.dp)) {
                PillButton("AUTO", status?.awbLocked == false) { onControl(listOf("wb_k" to "0")); onClose() }
                PillButton("LOCK", status?.awbLocked == true) { onControl(listOf("awb_lock" to if (status?.awbLocked == true) "0" else "1")); onClose() }
                listOf(2800, 3200, 4000, 4500, 5000, 5600, 6500).forEach { k ->
                    PillButton("${k}K", false) { onControl(listOf("wb_k" to "$k")); onClose() }
                }
            }
            "lens" -> {
                Row(Modifier.horizontalScroll(rememberScrollState()), horizontalArrangement = Arrangement.spacedBy(6.dp)) {
                    listOf("16mm f/1.4" to "1.4", "6mm f/1.2" to "1.2", "35mm f/1.6" to "1.6", "50mm f/1.4" to "1.4", "Anamorphic 1.33x" to "2.0").forEach { (n, f) ->
                        PillButton(n, status?.lens == n) { onControl(listOf("lens" to n, "fstop" to f)) }
                    }
                }
                Row(horizontalArrangement = Arrangement.spacedBy(8.dp), verticalAlignment = Alignment.CenterVertically) {
                    val on = status?.psfIntent != false
                    PillButton("LENS CORRECTION: ${if (on) "ON" else "OFF"}", on) { onControl(listOf("psf" to if (on) "0" else "1")) }
                    Text("SENSOR: ${status?.sensorModel ?: "Sony IMX477 (12.3MP)"}", color = Color(0x99FFFFFF), fontFamily = FontFamily.Monospace, fontSize = 9.sp)
                }
                Text("Applies calibrated distortion, shading & optical sharpness in post (RAW untouched).", color = Color(0x80FFFFFF), fontSize = 10.sp)
            }
            "codec" -> Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
                Row(horizontalArrangement = Arrangement.spacedBy(6.dp)) {
                    listOf("AN03" to "an03", "AN02" to "an02", "AN01" to "an01", "BL01" to "bl01", "VC-5" to "vc5").forEach { (l, c) ->
                        PillButton(l, status?.codec?.equals(c, ignoreCase = true) == true) { onControl(listOf("codec" to c)); onClose() }
                    }
                }
                if ((status?.codec ?: "AN03").equals("an03", ignoreCase = true)) {
                    Text("AN03 CHROMA / RATIO (CAQ)", color = Color(0x88FFFFFF), fontSize = 9.sp)
                    Row(horizontalArrangement = Arrangement.spacedBy(6.dp)) {
                        val curCaq = (status?.caq ?: "off").lowercase()
                        listOf("4:4:4 (OFF)" to "off", "MED (~10:1)" to "medium", "4:2:0 (~13:1)" to "high").forEach { (l, m) ->
                            PillButton(l, curCaq == m) { onControl(listOf("caq" to m)); onClose() }
                        }
                    }
                }
            }
            "look" -> {
                PillButton(if (lookBypass) "A/B: BYPASSED (TAP TO ENABLE)" else "A/B: LUT ACTIVE (TAP TO BYPASS)", lookBypass, onToggleBypass)
                Row(Modifier.horizontalScroll(rememberScrollState()), horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                    FilmLook.builtInPacks.forEach { pack ->
                        val isSel = !lookBypass && pack.id == selectedLook.id
                        Column(
                            modifier = Modifier
                                .width(114.dp)
                                .clip(RoundedCornerShape(10.dp))
                                .background(if (isSel) Color(0x33F97316) else Color(0x12FFFFFF))
                                .border(1.dp, if (isSel) pack.accent else BorderSubtle, RoundedCornerShape(10.dp))
                                .clickable { onSelectLook(pack) }
                                .padding(8.dp),
                            verticalArrangement = Arrangement.spacedBy(3.dp)
                        ) {
                            Text(pack.badge, color = Color.Black, fontFamily = FontFamily.Monospace, fontWeight = FontWeight.Black, fontSize = 9.sp,
                                modifier = Modifier.clip(RoundedCornerShape(4.dp)).background(pack.accent).padding(horizontal = 5.dp, vertical = 1.dp))
                            Text(pack.name, color = Color.White, fontWeight = FontWeight.Bold, fontSize = 11.sp)
                            Text(pack.subtitle, color = Color(0x99FFFFFF), fontFamily = FontFamily.Monospace, fontSize = 8.sp)
                        }
                    }
                }
            }
            "guides" -> {
                Row(Modifier.horizontalScroll(rememberScrollState()), horizontalArrangement = Arrangement.spacedBy(6.dp)) {
                    AspectGuide.entries.forEach { g -> PillButton(g.label, aspectGuide == g) { onAspectChange(g) } }
                }
                Row(horizontalArrangement = Arrangement.spacedBy(6.dp)) {
                    PillButton("3×3 THIRDS", showThirds, onToggleThirds)
                    PillButton("CROSSHAIR", showCrosshair, onToggleCrosshair)
                }
            }
            "takes" -> {
                if (takes.isEmpty()) Text("No takes recorded yet.", color = Color(0x88FFFFFF), fontSize = 11.sp)
                else Column(verticalArrangement = Arrangement.spacedBy(5.dp)) {
                    takes.take(6).forEach { tk ->
                        Row(
                            modifier = Modifier
                                .fillMaxWidth()
                                .clip(RoundedCornerShape(7.dp))
                                .background(Color(0x14FFFFFF))
                                .clickable { onDownloadTake(tk) }
                                .padding(horizontal = 10.dp, vertical = 7.dp),
                            horizontalArrangement = Arrangement.SpaceBetween
                        ) {
                            Text(tk.name, color = Color(0xFF60A5FA), fontFamily = FontFamily.Monospace, fontSize = 10.sp)
                            Text("%.1f MB".format(tk.sizeMb), color = Color.White, fontFamily = FontFamily.Monospace, fontSize = 10.sp)
                        }
                    }
                }
            }
            "settings" -> {
                Text("Connected: ${baseUrl ?: "None"}", color = Color(0xAAFFFFFF), fontFamily = FontFamily.Monospace, fontSize = 10.sp)
                Row(horizontalArrangement = Arrangement.spacedBy(8.dp), verticalAlignment = Alignment.CenterVertically) {
                    OutlinedTextField(
                        value = manualIp,
                        onValueChange = onManualIpChange,
                        singleLine = true,
                        modifier = Modifier.weight(1f)
                    )
                    PillButton("CONNECT", true) { onConnectIp(manualIp) }
                }
            }
        }
    }
}
