// SPDX-License-Identifier: Apache-2.0 OR MIT
package org.gpr.cinemamonitor

import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.ColorMatrix
import org.json.JSONArray
import org.json.JSONObject
import kotlin.math.max
import kotlin.math.roundToInt

enum class ScopeMode(val label: String, val needsPixelRaster: Boolean) {
    SIMPLE_2D("2D", false),
    FULL_HIST("HIST", true),
    WAVEFORM("WAVE", true),
    PARADE("PARADE", true),
    VECTORSCOPE("VEC", true);

    fun next(): ScopeMode = entries[(ordinal + 1) % entries.size]
}

enum class AspectGuide(val label: String, val ratio: Float?) {
    OPEN_GATE("OPEN GATE", null),
    SCOPE_239("2.39:1", 2.39f),
    FLAT_185("1.85:1", 1.85f),
    UHD_169("16:9", 16f / 9f),
    OPEN_43("4:3", 4f / 3f),
    VERTICAL_916("9:16", 9f / 16f),
    OFF("OFF", null)
}

data class FilmLook(
    val id: String,
    val badge: String,
    val name: String,
    val subtitle: String,
    val accent: Color,
    val matrix: ColorMatrix?
) {
    companion object {
        val builtInPacks: List<FilmLook> = listOf(
            FilmLook("filmic", "STD", "Filmic Neutral", "Log Highlight Rolloff", Color(0xFFF97316), null),
            FilmLook(
                "2383", "2383", "Kodak 2383 Print", "Rich Cinema Contrast", Color(0xFFF59E0B),
                ColorMatrix(floatArrayOf(
                    1.12f, 0.02f, -0.02f, 0f, -8f,
                    0.00f, 1.08f, 0.00f, 0f, -6f,
                    -0.02f, 0.01f, 1.02f, 0f, 4f,
                    0f, 0f, 0f, 1f, 0f
                ))
            ),
            FilmLook(
                "chrome", "CC", "Classic Chrome", "Muted Documentary", Color(0xFF38BDF8),
                ColorMatrix().apply {
                    setToSaturation(0.76f)
                    timesAssign(ColorMatrix(floatArrayOf(
                        1.08f, 0f, 0f, 0f, -6f,
                        0f, 1.08f, 0f, 0f, -5f,
                        0f, 0f, 1.08f, 0f, -2f,
                        0f, 0f, 0f, 1f, 0f
                    )))
                }
            ),
            FilmLook(
                "eterna", "ET", "Eterna Cinema", "Soft Pastel Shadows", Color(0xFF34D399),
                ColorMatrix().apply {
                    setToSaturation(0.84f)
                    timesAssign(ColorMatrix(floatArrayOf(
                        0.93f, 0f, 0f, 0f, 12f,
                        0f, 0.93f, 0f, 0f, 12f,
                        0f, 0f, 0.95f, 0f, 14f,
                        0f, 0f, 0f, 1f, 0f
                    )))
                }
            ),
            FilmLook(
                "800t", "800T", "CineStill 800T", "Cool Tungsten Night", Color(0xFFA78BFA),
                ColorMatrix(floatArrayOf(
                    1.08f, 0f, -0.04f, 0f, -10f,
                    0f, 1.04f, 0.02f, 0f, -2f,
                    -0.02f, 0.03f, 1.12f, 0f, 12f,
                    0f, 0f, 0f, 1f, 0f
                ))
            ),
            FilmLook(
                "trix", "BW", "Tri-X 400 B&W", "High-Contrast Mono", Color(0xFFE5E7EB),
                ColorMatrix().apply {
                    setToSaturation(0f)
                    timesAssign(ColorMatrix(floatArrayOf(
                        1.20f, 0f, 0f, 0f, -18f,
                        0f, 1.20f, 0f, 0f, -18f,
                        0f, 0f, 1.20f, 0f, -18f,
                        0f, 0f, 0f, 1f, 0f
                    )))
                }
            )
        )
    }
}

data class RecordedTake(
    val name: String,
    val bytes: Long
) {
    val sizeMb: Double get() = bytes / 1_048_576.0
}

data class ExposureMetrics(
    val avgIre: Int = 0,
    val clipPct: Double = 0.0,
    val crushPct: Double = 0.0
) {
    companion object {
        fun fromStatus(s: CameraStatus?): ExposureMetrics {
            val hr = s?.histR ?: return ExposureMetrics()
            val hg = s.histG ?: return ExposureMetrics()
            val hb = s.histB ?: return ExposureMetrics()
            if (hr.size != 32) return ExposureMetrics()
            var total = 0L
            var weighted = 0.0
            for (i in 0 until 32) {
                val v = hr[i] + hg[i] + hb[i]
                total += v
                weighted += i * v
            }
            val safeTotal = max(1L, total)
            val crush = hr[0] + hg[0] + hb[0]
            val clip = hr[31] + hg[31] + hb[31]
            return ExposureMetrics(
                avgIre = ((weighted / safeTotal / 31.0) * 100.0).roundToInt(),
                clipPct = clip * 100.0 / safeTotal,
                crushPct = crush * 100.0 / safeTotal
            )
        }
    }
}

data class CameraStatus(
    val recording: Boolean = false,
    val codec: String = "AN03",
    val caq: String = "off",
    val currentClip: String = "",
    val width: Int = 2028,
    val height: Int = 1520,
    val sampleBits: Int = 12,
    val fps: Int = 24,
    val recordedFrames: Long = 0,
    val overruns: Long = 0,
    val exposureUs: Long = 0,
    val analogueGain: Double = 1.0,
    val colourTemperatureK: Int = 5000,
    val focusZones: List<Double> = emptyList(),
    val focusZoom: Boolean = false,
    val peaking: Boolean = false,
    val falseColor: Boolean = false,
    val look: String = "filmic",
    val lens: String = "16mm f/1.4",
    val fstop: String = "1.4",
    val psfIntent: Boolean = true,
    val sensorModel: String = "Sony IMX477 (12.3MP)",
    val zebras: Boolean = false,
    val awbLocked: Boolean = false,
    val ettr: Boolean = false,
    val ettrHint: String = "",
    val diskFreeBytes: Long = 0,
    val estMinutesRemaining: Double = 0.0,
    val histR: IntArray? = null,
    val histG: IntArray? = null,
    val histB: IntArray? = null
) {
    val isoEstimate: Int get() = max(50, (analogueGain * 100.0).roundToInt())
    val shutterLabel: String
        get() = if (exposureUs > 0) "1/${max(1, (1_000_000.0 / exposureUs).roundToInt())}s" else "AUTO"
    val diskFreeGb: Double get() = diskFreeBytes / 1_073_741_824.0

    fun timecode(): String {
        val f = max(1, fps).toLong()
        val hh = recordedFrames / (f * 3600)
        val mm = (recordedFrames / (f * 60)) % 60
        val ss = (recordedFrames / f) % 60
        val ff = recordedFrames % f
        return "%02d:%02d:%02d:%02d".format(hh, mm, ss, ff)
    }

    companion object {
        private fun JSONArray?.toIntArray32(): IntArray? {
            if (this == null || length() != 32) return null
            return IntArray(32) { optInt(it, 0) }
        }

        fun parse(jsonText: String): CameraStatus {
            val o = JSONObject(jsonText)
            val fz = mutableListOf<Double>()
            o.optJSONArray("focus_zones")?.let { arr ->
                for (i in 0 until arr.length()) fz.add(arr.optDouble(i, 0.0))
            }
            return CameraStatus(
                recording = o.optBoolean("recording", false),
                codec = o.optString("codec", "AN03"),
                caq = o.optString("caq", "off"),
                currentClip = o.optString("current_clip", ""),
                width = o.optInt("width", 2028),
                height = o.optInt("height", 1520),
                sampleBits = o.optInt("sample_bits", 12),
                fps = o.optInt("fps", 24),
                recordedFrames = o.optLong("recorded_frames", 0L),
                overruns = o.optLong("overruns", 0L),
                exposureUs = o.optLong("exposure_us", 0L),
                analogueGain = o.optDouble("analogue_gain", 1.0),
                colourTemperatureK = o.optInt("colour_temperature_k", 5000),
                focusZones = fz,
                focusZoom = o.optBoolean("focus_zoom", false),
                peaking = o.optBoolean("peaking", false),
                falseColor = o.optBoolean("false_color", false),
                look = o.optString("look", "filmic"),
                lens = o.optString("lens", "16mm f/1.4"),
                fstop = o.optString("fstop", "1.4"),
                psfIntent = o.optBoolean("psf_intent", true),
                sensorModel = o.optString("sensor_model", "Sony IMX477 (12.3MP)"),
                zebras = o.optBoolean("zebras", false),
                awbLocked = o.optBoolean("awb_locked", false),
                ettr = o.optBoolean("ettr", false),
                ettrHint = o.optString("ettr_hint", ""),
                diskFreeBytes = o.optLong("disk_free_bytes", 0L),
                estMinutesRemaining = o.optDouble("est_minutes_remaining", 0.0),
                histR = o.optJSONArray("hist_r").toIntArray32(),
                histG = o.optJSONArray("hist_g").toIntArray32(),
                histB = o.optJSONArray("hist_b").toIntArray32()
            )
        }
    }
}
