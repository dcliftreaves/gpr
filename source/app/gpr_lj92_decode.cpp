// SPDX-License-Identifier: Apache-2.0 OR MIT
/* Zero-dependency ITU-T T.81 Lossless JPEG (SOF3 / LJ92) decoder for CinemaDNG ingest.
 * Reads a raw Lossless JPEG strip/tile bitstream from stdin and writes unpacked
 * uint16_t (little-endian) Bayer samples to stdout.
 * Supports 1, 2, or 4 interleaved components, predictors 1..7, 8..16-bit precision,
 * and DRI/RST restart markers (covering CinePi, Blackmagic, Magic Lantern, and Canon/Adobe DNG).
 */
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

namespace {

struct HuffTable {
    uint8_t bits[17]{};
    uint8_t vals[256]{};
    int32_t maxcode[18]{};
    int32_t valoffset[18]{};
    int16_t fast_sym[256]{};
    uint8_t fast_len[256]{};
    bool valid = false;

    void build() {
        int code = 0;
        int k = 0;
        for (int i = 1; i <= 16; ++i) {
            valoffset[i] = k - code;
            for (int j = 0; j < bits[i]; ++j) {
                ++code;
                ++k;
            }
            maxcode[i] = code;
            code <<= 1;
        }
        std::memset(fast_len, 0, sizeof(fast_len));
        int idx = 0;
        code = 0;
        for (int len = 1; len <= 16; ++len) {
            for (int j = 0; j < bits[len]; ++j) {
                if (len <= 8) {
                    int fill = 1 << (8 - len);
                    int base = code << (8 - len);
                    for (int f = 0; f < fill; ++f) {
                        fast_sym[base + f] = vals[idx];
                        fast_len[base + f] = (uint8_t)len;
                    }
                }
                ++code;
                ++idx;
            }
            code <<= 1;
        }
        valid = true;
    }
};

struct BitReader {
    const uint8_t *data = nullptr;
    size_t size = 0;
    size_t pos = 0;
    uint64_t bitbuf = 0;
    int bitcnt = 0;

    inline void refill() {
        while (bitcnt <= 56) {
            uint8_t b = 0;
            if (pos < size) {
                b = data[pos++];
                if (b == 0xFF) {
                    if (pos < size) {
                        uint8_t next = data[pos];
                        if (next == 0x00) {
                            pos++; /* stuffed 0xFF00 -> literal 0xFF */
                        } else if (next >= 0xD0 && next <= 0xD7) {
                            /* restart marker encountered; leave for caller */
                            pos--;
                            b = 0;
                        } else {
                            pos--;
                            b = 0;
                        }
                    }
                }
            }
            bitbuf = (bitbuf << 8) | b;
            bitcnt += 8;
        }
    }

    inline int decode_huff(const HuffTable &ht) {
        if (bitcnt < 16) refill();
        uint32_t peek8 = (uint32_t)((bitbuf >> (bitcnt - 8)) & 0xFFU);
        uint8_t fl = ht.fast_len[peek8];
        if (fl) {
            bitcnt -= fl;
            return ht.fast_sym[peek8];
        }
        int code = 0;
        for (int len = 1; len <= 16; ++len) {
            if (bitcnt < 1) refill();
            code = (code << 1) | (int)((bitbuf >> (--bitcnt)) & 1U);
            if (code < ht.maxcode[len]) {
                return ht.vals[code + ht.valoffset[len]];
            }
        }
        return 0;
    }

    inline int32_t receive_extend(int ssss) {
        if (ssss == 0) return 0;
        if (ssss == 16) return 32768; /* ITU-T T.81 lossless 16-bit special diff */
        if (bitcnt < ssss) refill();
        bitcnt -= ssss;
        int32_t v = (int32_t)((bitbuf >> bitcnt) & ((1ULL << ssss) - 1ULL));
        if (v < (1 << (ssss - 1))) {
            v -= (1 << ssss) - 1;
        }
        return v;
    }

    void align_to_restart() {
        bitbuf = 0;
        bitcnt = 0;
        while (pos + 1 < size) {
            if (data[pos] == 0xFF && data[pos + 1] >= 0xD0 && data[pos + 1] <= 0xD7) {
                pos += 2;
                return;
            }
            pos++;
        }
    }
};

static inline uint16_t rd16be(const uint8_t *p) {
    return (uint16_t)((p[0] << 8) | p[1]);
}

bool decode_lj92(const uint8_t *buf, size_t len, std::vector<uint16_t> &out) {
    if (len < 4 || buf[0] != 0xFF || buf[1] != 0xD8) return false;
    size_t pos = 2;
    HuffTable htables[4];
    int precision = 0, height = 0, width = 0, ncomp = 0;
    int comp_ids[4]{};
    int comp_ht[4]{};
    int predictor = 1;
    int pt_transform = 0;
    uint32_t restart_interval = 0;

    while (pos + 2 <= len) {
        while (pos < len && buf[pos] != 0xFF) pos++;
        while (pos < len && buf[pos] == 0xFF) pos++;
        if (pos >= len) return false;
        uint8_t marker = buf[pos++];
        if (marker == 0xD9) break; /* EOI */
        if (marker == 0x00 || (marker >= 0xD0 && marker <= 0xD7)) continue;
        if (pos + 2 > len) return false;
        uint16_t seg_len = rd16be(buf + pos);
        if (seg_len < 2 || pos + seg_len > len) return false;
        const uint8_t *seg = buf + pos + 2;
        size_t slen = seg_len - 2;
        pos += seg_len;

        if (marker == 0xC3) { /* SOF3: Lossless */
            if (slen < 6) return false;
            precision = seg[0];
            height = rd16be(seg + 1);
            width = rd16be(seg + 3);
            ncomp = seg[5];
            if (ncomp < 1 || ncomp > 4 || slen < (size_t)(6 + ncomp * 3)) return false;
            for (int c = 0; c < ncomp; ++c) comp_ids[c] = seg[6 + c * 3];
        } else if (marker == 0xC4) { /* DHT */
            size_t p = 0;
            while (p < slen) {
                uint8_t tc_th = seg[p++];
                int th = tc_th & 0x0F;
                if (th >= 4 || p + 16 > slen) return false;
                HuffTable &ht = htables[th];
                int total = 0;
                for (int i = 1; i <= 16; ++i) {
                    ht.bits[i] = seg[p++];
                    total += ht.bits[i];
                }
                if (total > 256 || p + (size_t)total > slen) return false;
                std::memcpy(ht.vals, seg + p, (size_t)total);
                p += (size_t)total;
                ht.build();
            }
        } else if (marker == 0xDD) { /* DRI */
            if (slen >= 2) restart_interval = rd16be(seg);
        } else if (marker == 0xDA) { /* SOS */
            if (slen < 1) return false;
            int ns = seg[0];
            if (ns != ncomp || slen < (size_t)(1 + ns * 2 + 3)) return false;
            for (int i = 0; i < ns; ++i) {
                int cid = seg[1 + i * 2];
                int td = (seg[2 + i * 2] >> 4) & 0x0F;
                for (int c = 0; c < ncomp; ++c) {
                    if (comp_ids[c] == cid) comp_ht[c] = td;
                }
            }
            predictor = seg[1 + ns * 2];
            pt_transform = seg[3 + ns * 2] & 0x0F;

            if (width <= 0 || height <= 0 || precision < 2 || precision > 16) return false;
            for (int c = 0; c < ncomp; ++c) {
                if (comp_ht[c] >= 4 || !htables[comp_ht[c]].valid) return false;
            }

            const size_t row_elems = (size_t)width * (size_t)ncomp;
            out.assign((size_t)height * row_elems, 0);
            BitReader br{buf, len, pos, 0, 0};
            const int32_t init_pred = 1 << (precision - pt_transform - 1);
            uint32_t mcu_cnt = 0;

            for (int y = 0; y < height; ++y) {
                uint16_t *cur = out.data() + (size_t)y * row_elems;
                const uint16_t *prev = (y > 0) ? (cur - row_elems) : nullptr;
                for (int x = 0; x < width; ++x) {
                    bool restart_here = (restart_interval > 0 && mcu_cnt > 0 && (mcu_cnt % restart_interval) == 0);
                    if (restart_here) br.align_to_restart();
                    bool first_in_rst = (y == 0 && x == 0) || restart_here;
                    for (int c = 0; c < ncomp; ++c) {
                        int32_t pred = init_pred;
                        if (!first_in_rst) {
                            if (x == 0) {
                                pred = prev ? prev[c] : init_pred;
                            } else if (y == 0) {
                                pred = cur[(x - 1) * ncomp + c];
                            } else {
                                int32_t ra = cur[(x - 1) * ncomp + c];
                                int32_t rb = prev[x * ncomp + c];
                                int32_t rc = prev[(x - 1) * ncomp + c];
                                switch (predictor) {
                                    case 1: pred = ra; break;
                                    case 2: pred = rb; break;
                                    case 3: pred = rc; break;
                                    case 4: pred = ra + rb - rc; break;
                                    case 5: pred = ra + ((rb - rc) >> 1); break;
                                    case 6: pred = rb + ((ra - rc) >> 1); break;
                                    case 7: pred = (ra + rb) >> 1; break;
                                    default: pred = ra; break;
                                }
                            }
                        }
                        int ssss = br.decode_huff(htables[comp_ht[c]]);
                        int32_t diff = br.receive_extend(ssss);
                        uint16_t sample = (uint16_t)((pred + diff) & 0xFFFF);
                        cur[x * ncomp + c] = (uint16_t)(sample << pt_transform);
                    }
                    mcu_cnt++;
                }
            }
            return true;
        }
    }
    return false;
}

} // namespace

int main() {
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    std::vector<uint8_t> in;
    uint8_t chunk[65536];
    size_t n = 0;
    while ((n = std::fread(chunk, 1, sizeof(chunk), stdin)) > 0) {
        in.insert(in.end(), chunk, chunk + n);
    }
    std::vector<uint16_t> out;
    if (!decode_lj92(in.data(), in.size(), out)) {
        std::fprintf(stderr, "gpr_lj92_decode: invalid or unsupported Lossless JPEG stream\n");
        return 1;
    }
    if (!out.empty()) {
        std::fwrite(out.data(), sizeof(uint16_t), out.size(), stdout);
    }
    return 0;
}
