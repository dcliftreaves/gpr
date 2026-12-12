// SPDX-License-Identifier: Apache-2.0 OR MIT
package org.gpr.cinemamonitor

import android.content.Context
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.net.nsd.NsdManager
import android.net.nsd.NsdServiceInfo
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import org.json.JSONArray
import java.io.BufferedInputStream
import java.io.ByteArrayOutputStream
import java.net.HttpURLConnection
import java.net.URL
import java.net.URLEncoder

data class DiscoveredCamera(
    val name: String,
    val baseUrl: String,
    val transport: String
)

class CameraClient(private val context: Context) {
    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
    private val prefs = context.getSharedPreferences("gpr_monitor", Context.MODE_PRIVATE)
    private val nsdManager = context.getSystemService(Context.NSD_SERVICE) as? NsdManager

    private val _baseUrl = MutableStateFlow<String?>(null)
    val baseUrl: StateFlow<String?> = _baseUrl.asStateFlow()

    private val _discovered = MutableStateFlow<List<DiscoveredCamera>>(emptyList())
    val discovered: StateFlow<List<DiscoveredCamera>> = _discovered.asStateFlow()

    private val _isScanning = MutableStateFlow(true)
    val isScanning: StateFlow<Boolean> = _isScanning.asStateFlow()

    private val _status = MutableStateFlow<CameraStatus?>(null)
    val status: StateFlow<CameraStatus?> = _status.asStateFlow()

    private val _frame = MutableStateFlow<Bitmap?>(null)
    val frame: StateFlow<Bitmap?> = _frame.asStateFlow()

    private val _takes = MutableStateFlow<List<RecordedTake>>(emptyList())
    val takes: StateFlow<List<RecordedTake>> = _takes.asStateFlow()

    private var pollJob: Job? = null
    private var streamJob: Job? = null
    private var discoveryListener: NsdManager.DiscoveryListener? = null

    fun start() {
        startNsdDiscovery()
        scope.launch {
            val last = prefs.getString("last_url", null)
            val candidates = buildList {
                add(DiscoveredCamera("USB-C Cinema Camera", "http://10.55.0.1:8080", "USB-C"))
                add(DiscoveredCamera("GPR Pi Camera (.local)", "http://gpr-pi.local:8080", "LAN"))
                if (!last.isNullOrBlank()) add(DiscoveredCamera("Last Camera", last, "SAVED"))
            }
            for (cand in candidates) {
                if (_baseUrl.value != null) break
                if (probeStatus(cand.baseUrl)) {
                    addDiscovered(cand)
                    connect(cand.baseUrl)
                    break
                }
            }
            _isScanning.value = false
        }
    }

    fun stop() {
        pollJob?.cancel()
        streamJob?.cancel()
        discoveryListener?.let {
            try { nsdManager?.stopServiceDiscovery(it) } catch (_: Exception) {}
        }
        discoveryListener = null
    }

    fun normalizeUrl(raw: String): String {
        val t = raw.trim().removeSuffix("/")
        if (t.isEmpty()) return ""
        val withScheme = if (t.startsWith("http://") || t.startsWith("https://")) t else "http://$t"
        val hostPart = withScheme.substringAfter("://")
        return if (hostPart.contains(":")) withScheme else "$withScheme:8080"
    }

    fun connect(rawUrl: String) {
        val url = normalizeUrl(rawUrl)
        if (url.isEmpty()) return
        _baseUrl.value = url
        prefs.edit().putString("last_url", url).apply()
        startLoops(url)
    }

    fun sendControl(params: List<Pair<String, String>>) {
        val base = _baseUrl.value ?: return
        scope.launch {
            try {
                val q = params.joinToString("&") { (k, v) ->
                    "${URLEncoder.encode(k, "UTF-8")}=${URLEncoder.encode(v, "UTF-8")}"
                }
                val conn = URL("$base/control?$q").openConnection() as HttpURLConnection
                conn.requestMethod = "POST"
                conn.connectTimeout = 2000
                conn.readTimeout = 2000
                conn.responseCode
                conn.disconnect()
                fetchStatusOnce(base)
            } catch (_: Exception) {}
        }
    }

    fun refreshTakes() {
        val base = _baseUrl.value ?: return
        scope.launch {
            try {
                val conn = URL("$base/takes").openConnection() as HttpURLConnection
                conn.connectTimeout = 2500
                conn.readTimeout = 3000
                val text = conn.inputStream.bufferedReader().readText()
                conn.disconnect()
                val arr = JSONArray(text)
                val out = mutableListOf<RecordedTake>()
                for (i in 0 until arr.length()) {
                    val o = arr.getJSONObject(i)
                    out.add(RecordedTake(o.optString("name"), o.optLong("bytes")))
                }
                _takes.value = out
            } catch (_: Exception) {}
        }
    }

    private fun startLoops(base: String) {
        pollJob?.cancel()
        streamJob?.cancel()
        pollJob = scope.launch {
            refreshTakes()
            while (isActive) {
                fetchStatusOnce(base)
                delay(320)
            }
        }
        streamJob = scope.launch {
            while (isActive) {
                try {
                    val conn = URL("$base/stream.mjpg?t=${System.currentTimeMillis()}").openConnection() as HttpURLConnection
                    conn.connectTimeout = 3500
                    conn.readTimeout = 5000
                    BufferedInputStream(conn.inputStream, 32768).use { inp ->
                        val frameBuf = ByteArrayOutputStream(65536)
                        var prev = -1
                        var inJpeg = false
                        val chunk = ByteArray(8192)
                        while (isActive) {
                            val n = inp.read(chunk)
                            if (n <= 0) break
                            for (i in 0 until n) {
                                val b = chunk[i].toInt() and 0xFF
                                if (!inJpeg) {
                                    if (prev == 0xFF && b == 0xD8) {
                                        frameBuf.reset()
                                        frameBuf.write(0xFF)
                                        frameBuf.write(0xD8)
                                        inJpeg = true
                                    }
                                } else {
                                    frameBuf.write(b)
                                    if (prev == 0xFF && b == 0xD9) {
                                        val bytes = frameBuf.toByteArray()
                                        BitmapFactory.decodeByteArray(bytes, 0, bytes.size)?.let { bmp ->
                                            _frame.value = bmp
                                        }
                                        inJpeg = false
                                    }
                                }
                                prev = b
                            }
                        }
                    }
                    conn.disconnect()
                } catch (_: Exception) {
                    delay(700)
                }
            }
        }
    }

    private fun fetchStatusOnce(base: String) {
        try {
            val conn = URL("$base/status").openConnection() as HttpURLConnection
            conn.connectTimeout = 1500
            conn.readTimeout = 1500
            val body = conn.inputStream.bufferedReader().readText()
            conn.disconnect()
            _status.value = CameraStatus.parse(body)
        } catch (_: Exception) {}
    }

    private fun probeStatus(base: String): Boolean {
        return try {
            val conn = URL("$base/status").openConnection() as HttpURLConnection
            conn.connectTimeout = 1200
            conn.readTimeout = 1200
            val ok = conn.responseCode == 200
            conn.disconnect()
            ok
        } catch (_: Exception) { false }
    }

    private fun addDiscovered(cam: DiscoveredCamera) {
        val cur = _discovered.value
        if (cur.none { it.baseUrl == cam.baseUrl }) {
            _discovered.value = cur + cam
        }
    }

    @Suppress("DEPRECATION")
    private fun startNsdDiscovery() {
        val mgr = nsdManager ?: return
        val listener = object : NsdManager.DiscoveryListener {
            override fun onDiscoveryStarted(regType: String) {}
            override fun onServiceFound(service: NsdServiceInfo) {
                if (service.serviceType.contains("_gprcam._tcp")) {
                    mgr.resolveService(service, object : NsdManager.ResolveListener {
                        override fun onResolveFailed(serviceInfo: NsdServiceInfo, errorCode: Int) {}
                        override fun onServiceResolved(serviceInfo: NsdServiceInfo) {
                            val host = serviceInfo.host?.hostAddress ?: return
                            val port = if (serviceInfo.port > 0) serviceInfo.port else 8080
                            val url = "http://$host:$port"
                            val found = DiscoveredCamera(serviceInfo.serviceName, url, "Bonjour")
                            addDiscovered(found)
                            if (_baseUrl.value == null) connect(url)
                        }
                    })
                }
            }
            override fun onServiceLost(service: NsdServiceInfo) {}
            override fun onDiscoveryStopped(serviceType: String) {}
            override fun onStartDiscoveryFailed(serviceType: String, errorCode: Int) {}
            override fun onStopDiscoveryFailed(serviceType: String, errorCode: Int) {}
        }
        discoveryListener = listener
        try {
            mgr.discoverServices("_gprcam._tcp.", NsdManager.PROTOCOL_DNS_SD, listener)
        } catch (_: Exception) {}
    }
}
