// SPDX-License-Identifier: Apache-2.0 OR MIT
package org.gpr.cinemamonitor

import android.graphics.Bitmap
import kotlin.math.cos
import kotlin.math.ln
import kotlin.math.max
import kotlin.math.min
import kotlin.math.pow
import kotlin.math.roundToInt
import kotlin.math.sin

object ScopeRasterizer {
    private const val SAMPLE_W = 192
    private const val SAMPLE_H = 108
    private const val OUT_W = 240
    private const val OUT_H = 128

    fun render(frame: Bitmap, mode: ScopeMode): Pair<Bitmap?, ExposureMetrics> {
        val scaled = Bitmap.createScaledBitmap(frame, SAMPLE_W, SAMPLE_H, false)
        val pixels = IntArray(SAMPLE_W * SAMPLE_H)
        scaled.getPixels(pixels, 0, SAMPLE_W, 0, 0, SAMPLE_W, SAMPLE_H)
        if (scaled != frame) scaled.recycle()

        var sumY = 0L
        var clip = 0
        var crush = 0
        for (p in pixels) {
            val r = (p ushr 16) and 0xFF
            val g = (p ushr 8) and 0xFF
            val b = p and 0xFF
            sumY += (54 * r + 183 * g + 19 * b) ushr 8
            if (r >= 250 || g >= 250 || b >= 250) clip++
            if (r <= 5 && g <= 5 && b <= 5) crush++
        }
        val n = pixels.size
        val metrics = ExposureMetrics(
            avgIre = (sumY.toDouble() / n / 255.0 * 100.0).roundToInt(),
            clipPct = clip * 100.0 / n,
            crushPct = crush * 100.0 / n
        )
        if (!mode.needsPixelRaster) return null to metrics

        val out = IntArray(OUT_W * OUT_H)
        when (mode) {
            ScopeMode.FULL_HIST -> renderHistogram(pixels, out)
            ScopeMode.WAVEFORM -> renderWaveform(pixels, out)
            ScopeMode.PARADE -> renderParade(pixels, out)
            ScopeMode.VECTORSCOPE -> renderVectorscope(pixels, out)
            ScopeMode.SIMPLE_2D -> {}
        }
        val bmp = Bitmap.createBitmap(out, OUT_W, OUT_H, Bitmap.Config.ARGB_8888)
        return bmp to metrics
    }

    private fun argb(r: Float, g: Float, b: Float, a: Float = 1f): Int {
        val ri = (min(1f, max(0f, r)) * 255f).toInt()
        val gi = (min(1f, max(0f, g)) * 255f).toInt()
        val bi = (min(1f, max(0f, b)) * 255f).toInt()
        val ai = (min(1f, max(0f, a)) * 255f).toInt()
        return (ai shl 24) or (ri shl 16) or (gi shl 8) or bi
    }

    private fun renderHistogram(px: IntArray, out: IntArray) {
        val hr = FloatArray(OUT_W)
        val hg = FloatArray(OUT_W)
        val hb = FloatArray(OUT_W)
        val hy = FloatArray(OUT_W)
        for (p in px) {
            val r = (p ushr 16) and 0xFF
            val g = (p ushr 8) and 0xFF
            val b = p and 0xFF
            val y = (54 * r + 183 * g + 19 * b) ushr 8
            hr[r * (OUT_W - 1) / 255]++
            hg[g * (OUT_W - 1) / 255]++
            hb[b * (OUT_W - 1) / 255]++
            hy[y * (OUT_W - 1) / 255]++
        }
        var peak = 1f
        for (i in 4 until OUT_W - 4) peak = max(peak, max(max(hr[i], hg[i]), max(hb[i], hy[i])))
        peak *= 1.1f
        for (x in 0 until OUT_W) {
            val tr = OUT_H - 1 - min(OUT_H - 2, (hr[x] / peak * (OUT_H - 4)).toInt())
            val tg = OUT_H - 1 - min(OUT_H - 2, (hg[x] / peak * (OUT_H - 4)).toInt())
            val tb = OUT_H - 1 - min(OUT_H - 2, (hb[x] / peak * (OUT_H - 4)).toInt())
            val ty = OUT_H - 1 - min(OUT_H - 2, (hy[x] / peak * (OUT_H - 4)).toInt())
            for (y in 0 until OUT_H) {
                var rf = 0f; var gf = 0f; var bf = 0f
                if (y >= ty) { rf += 0.22f; gf += 0.22f; bf += 0.22f }
                if (y >= tr) rf = min(1f, rf + if (y <= tr + 1) 0.98f else 0.68f)
                if (y >= tg) gf = min(1f, gf + if (y <= tg + 1) 0.98f else 0.68f)
                if (y >= tb) bf = min(1f, bf + if (y <= tb + 1) 1.0f else 0.72f)
                if (max(rf, max(gf, bf)) > 0.01f) out[y * OUT_W + x] = argb(rf, gf, bf)
            }
        }
    }

    private fun renderWaveform(px: IntArray, out: IntArray) {
        val acc = FloatArray(OUT_W * OUT_H)
        for (sy in 0 until SAMPLE_H) {
            for (sx in 0 until SAMPLE_W) {
                val p = px[sy * SAMPLE_W + sx]
                val y = (54 * ((p ushr 16) and 0xFF) + 183 * ((p ushr 8) and 0xFF) + 19 * (p and 0xFF)) ushr 8
                val ox = sx * OUT_W / SAMPLE_W
                val oy = OUT_H - 1 - (y * (OUT_H - 1) / 255)
                acc[oy * OUT_W + ox]++
            }
        }
        val denom = ln(17f)
        for (y in 0 until OUT_H) {
            val yU = max(0, y - 1); val yD = min(OUT_H - 1, y + 1)
            val bR = if (y <= 13) 1f else 0.14f
            val bG = if (y <= 5) 0.22f else if (y <= 13) 0.82f else 0.96f
            val bB = if (y <= 5) 0.18f else if (y <= 13) 0.16f else 0.52f
            for (x in 0 until OUT_W) {
                val d = acc[y * OUT_W + x] + (acc[yU * OUT_W + x] + acc[yD * OUT_W + x]) * 0.28f
                if (d < 0.05f) continue
                val nm = min(1f, ln(1f + d * 2.4f) / denom)
                val core = if (nm > 0.5f) ((nm - 0.5f) / 0.5f).pow(1.3f) else 0f
                val it = nm.pow(0.78f)
                out[y * OUT_W + x] = argb(bR * it + (1f - bR) * core * 0.9f, bG * it + (1f - bG) * core * 0.9f, bB * it + (1f - bB) * core * 0.9f)
            }
        }
    }

    private fun renderParade(px: IntArray, out: IntArray) {
        val pw = 78; val gap = 3
        val aR = FloatArray(pw * OUT_H)
        val aG = FloatArray(pw * OUT_H)
        val aB = FloatArray(pw * OUT_H)
        for (sy in 0 until SAMPLE_H) {
            for (sx in 0 until SAMPLE_W) {
                val p = px[sy * SAMPLE_W + sx]
                val cx = sx * pw / SAMPLE_W
                aR[(OUT_H - 1 - (((p ushr 16) and 0xFF) * (OUT_H - 1) / 255)) * pw + cx]++
                aG[(OUT_H - 1 - (((p ushr 8) and 0xFF) * (OUT_H - 1) / 255)) * pw + cx]++
                aB[(OUT_H - 1 - ((p and 0xFF) * (OUT_H - 1) / 255)) * pw + cx]++
            }
        }
        val denom = ln(22f)
        val panels = listOf(
            Triple(aR, 0, floatArrayOf(1f, 0.16f, 0.16f)),
            Triple(aG, pw + gap, floatArrayOf(0.14f, 0.98f, 0.38f)),
            Triple(aB, (pw + gap) * 2, floatArrayOf(0.18f, 0.54f, 1f))
        )
        for ((a, xo, rgb) in panels) {
            for (y in 0 until OUT_H) {
                val yU = max(0, y - 1); val yD = min(OUT_H - 1, y + 1)
                for (x in 0 until pw) {
                    val d = a[y * pw + x] + (a[yU * pw + x] + a[yD * pw + x]) * 0.28f
                    if (d < 0.05f) continue
                    val nm = min(1f, ln(1f + d * 2.1f) / denom)
                    val core = if (nm > 0.52f) ((nm - 0.52f) / 0.48f).pow(1.35f) else 0f
                    val it = nm.pow(0.78f)
                    out[y * OUT_W + xo + x] = argb(
                        rgb[0] * it + (1f - rgb[0]) * core * 0.88f,
                        rgb[1] * it + (1f - rgb[1]) * core * 0.88f,
                        rgb[2] * it + (1f - rgb[2]) * core * 0.88f
                    )
                }
            }
        }
    }

    private fun renderVectorscope(px: IntArray, out: IntArray) {
        val cx = OUT_W * 0.5f; val cy = OUT_H * 0.5f; val rad = OUT_H * 0.45f
        val acc = FloatArray(OUT_W * OUT_H)
        val rS = FloatArray(OUT_W * OUT_H)
        val gS = FloatArray(OUT_W * OUT_H)
        val bS = FloatArray(OUT_W * OUT_H)
        for (p in px) {
            val r = ((p ushr 16) and 0xFF) / 255f
            val g = ((p ushr 8) and 0xFF) / 255f
            val b = (p and 0xFF) / 255f
            val cb = -0.1146f * r - 0.3854f * g + 0.5f * b
            val cr = 0.5f * r - 0.4542f * g - 0.0458f * b
            val x = (cx + cb * 2f * rad).roundToInt()
            val y = (cy - cr * 2f * rad).roundToInt()
            if (x in 1 until OUT_W - 1 && y in 1 until OUT_H - 1) {
                val k = y * OUT_W + x
                acc[k]++; rS[k] += r; gS[k] += g; bS[k] += b
            }
        }
        val denom = ln(26f)
        for (k in acc.indices) {
            val d = acc[k]
            if (d <= 0f) continue
            val nm = min(1f, ln(1f + d * 2.2f) / denom)
            val m = max(0.05f, max(rS[k] / d, max(gS[k] / d, bS[k] / d)))
            out[k] = argb((rS[k] / d / m) * (0.5f + 0.5f * nm), (gS[k] / d / m) * (0.5f + 0.5f * nm), (bS[k] / d / m) * (0.5f + 0.5f * nm))
        }
    }
}
