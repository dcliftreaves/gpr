/* SPDX-License-Identifier: Apache-2.0 OR MIT */
#include "gpr_capture.h"
#include "gpr_bayer_lossless.h"
#include "gpr_bayer_anscombe.h"
#include "vc5_encoder.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>
#include <zlib.h>

namespace {
using Clock = std::chrono::steady_clock;
uint64_t elapsed(Clock::time_point start) {
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-start).count());
}
struct Workspace {
    std::vector<uint8_t> bytes;
    size_t offset = 0, peak = 0, fallback_bytes = 0, fallback_peak = 0;
    std::map<void *, size_t> fallback;
    explicit Workspace(size_t capacity) : bytes(capacity, 0) {}
    void *alloc(size_t n) noexcept {
        if (n > SIZE_MAX-63) return nullptr;
        size_t aligned = (n+63) & ~size_t(63);
        if (offset <= bytes.size() && aligned <= bytes.size()-offset) {
            void *result = bytes.data()+offset;
            offset += aligned; peak = std::max(peak, offset); return result;
        }
        void *result = std::malloc(n);
        if (!result) return nullptr;
        try { fallback.emplace(result, n); }
        catch (...) { std::free(result); return nullptr; }
        fallback_bytes += n; fallback_peak = std::max(fallback_peak, fallback_bytes);
        return result;
    }
    void free(void *p) noexcept {
        auto it = fallback.find(p);
        if (it != fallback.end()) {
            fallback_bytes -= it->second; std::free(p); fallback.erase(it);
        }
    }
    // Only standalone malloc blocks can outlive an arena reset. Transfer
    // their ownership to the queued frame; never detach an arena slice.
    bool detach(void *p) noexcept {
        auto it=fallback.find(p);
        if (it==fallback.end()) return false;
        fallback_bytes-=it->second;fallback.erase(it);return true;
    }
    void reset() noexcept {
        for (const auto &entry : fallback) std::free(entry.first);
        fallback.clear(); fallback_bytes = 0; offset = 0;
    }
    ~Workspace() { reset(); }
};
thread_local Workspace *current_workspace = nullptr;
void *workspace_alloc(size_t n) { return current_workspace ? current_workspace->alloc(n) : nullptr; }
void workspace_free(void *p) { if (current_workspace) current_workspace->free(p); }
uint32_t copy_and_crc32(uint8_t *dst, const void *src, size_t size) {
    const uint8_t *p = static_cast<const uint8_t *>(src);
    uint32_t crc = 0;
    constexpr size_t kChunk = 65536;
    while (size > 0) {
        size_t n = std::min(size, kChunk);
        std::memcpy(dst, p, n);
        crc = gpr_gvid_crc32(crc, dst, n);
        dst += n;
        p += n;
        size -= n;
    }
    return crc;
}
struct Slot {
    struct FreePayload {void operator()(uint8_t *p) const {std::free(p);}};
    std::vector<uint8_t> raw, payload, metadata;
    std::unique_ptr<uint8_t,FreePayload> encoded;
    const uint8_t *payload_data() const {return encoded ? encoded.get():payload.data();}
    size_t payload_size = 0;
    uint32_t payload_crc = 0;
    uint64_t index = 0, timestamp = 0, encode_ns = 0;
    const uint8_t *input = nullptr;
    gpr_capture_release_fn release = nullptr;
    void *release_user = nullptr;
    bool has_anscombe = false;
    gpr_anscombe_params anscombe = {};
};
}

struct gpr_capture {
    gpr_capture_config cfg;
    char codec[4] = {'V','C','5','\0'};
    uint32_t an03_caq_mode = 0;
    gpr_capture_callbacks callbacks;
    gpr_capture_encoded_fn encoded=nullptr;
    void *encoded_user=nullptr;
    gpr_capture_preview_fn preview=nullptr;
    void *preview_user=nullptr;
    gpr_capture_preview_row_fn preview_rows=nullptr;
    void *preview_row_user=nullptr;
    gpr_capture_encoder_wait_fn encoder_wait=nullptr;
    void *encoder_wait_user=nullptr;
    bool encoder_wait_active=false;
    struct PreviewContext {gpr_capture *capture;Slot *slot;};
    static void coefficients(void *user,const vc5_preview_coefficients *view) noexcept {
        auto &context=*static_cast<PreviewContext *>(user);
        try {context.capture->preview(context.capture->preview_user,context.slot->index,context.slot->timestamp,view);}
        catch (...) {context.capture->fail(GPR_CAPTURE_NOMEM);}
    }
    static void row_coefficients(void *user,const vc5_preview_row *row) noexcept {
        auto &context=*static_cast<PreviewContext *>(user);
        try {context.capture->preview_rows(context.capture->preview_row_user,
            context.slot->index,context.slot->timestamp,row);}
        catch (...) {context.capture->fail(GPR_CAPTURE_NOMEM);}
    }
    std::vector<uint8_t> metadata;
    std::vector<Slot> slots;
    Workspace workspace;
    std::mutex mutex;
    std::timed_mutex submission;
    std::condition_variable changed;
    std::vector<size_t> available, raw_queue;
    std::map<uint64_t, size_t> ready_encoded;
    std::vector<std::thread> encoders;
    std::thread writer;
    size_t active_encoders = 0;
    gpr_capture_stats stats = {};
    bool closing = false, encoder_done = false, writer_done = false;
    uint64_t next_index = 0, next_write_index = 0, last_timestamp = 0;

    gpr_capture(const gpr_capture_config &config, const gpr_capture_callbacks &cb)
        : cfg(config), callbacks(cb), slots(config.max_inflight), workspace(config.workspace_bytes) {
        if (config.metadata_size) metadata.assign(static_cast<const uint8_t *>(config.metadata),
                    static_cast<const uint8_t *>(config.metadata)+config.metadata_size);
        available.reserve(slots.size()); raw_queue.reserve(slots.size());
        for (size_t i=0; i<slots.size(); ++i) {
            slots[i].metadata.reserve(GPR_GVID_METADATA_LIMIT);
            available.push_back(i);
        }
    }
    void release_locked(size_t i, bool discard) {
        slots[i].encoded.reset();
        available.push_back(i); --stats.inflight;
        if (discard) ++stats.discarded;
        changed.notify_all();
    }
    void fail_locked(int error) {
        if (!stats.error) stats.error = error;
        closing = true;
        // Raw input leases must be released on the codec thread, outside locks.
        // That worker drains raw_queue before reporting encoder_done.
        for (auto &kv : ready_encoded) release_locked(kv.second, true);
        ready_encoded.clear();
        changed.notify_all();
    }
    void fail(int error) { std::lock_guard<std::mutex> lock(mutex); fail_locked(error); }
    void release_input(Slot &slot) {
        auto callback=slot.release; slot.release=nullptr;
        slot.input=nullptr;
        if (callback) callback(slot.release_user);
    }
    void encode_loop() noexcept {
        size_t owned=SIZE_MAX;
        current_workspace = &workspace;
        try {
            vc5_encoder_parameters p = {};
            vc5_encoder_parameters_set_default(&p);
            p.input_width=cfg.video.width; p.input_height=cfg.video.height; p.input_pitch=cfg.video.width*2;
            p.quality_setting=static_cast<VC5_ENCODER_QUALITY_SETTING>(cfg.video.quality);
            static const VC5_ENCODER_PIXEL_FORMAT formats[4][3] = {
                {VC5_ENCODER_PIXEL_FORMAT_RGGB_12,VC5_ENCODER_PIXEL_FORMAT_RGGB_14,VC5_ENCODER_PIXEL_FORMAT_RGGB_16},
                {VC5_ENCODER_PIXEL_FORMAT_GBRG_12,VC5_ENCODER_PIXEL_FORMAT_GBRG_14,VC5_ENCODER_PIXEL_FORMAT_GBRG_16},
                {VC5_ENCODER_PIXEL_FORMAT_GRBG_12,VC5_ENCODER_PIXEL_FORMAT_GRBG_14,VC5_ENCODER_PIXEL_FORMAT_GRBG_16},
                {VC5_ENCODER_PIXEL_FORMAT_BGGR_12,VC5_ENCODER_PIXEL_FORMAT_BGGR_14,VC5_ENCODER_PIXEL_FORMAT_BGGR_16}};
            unsigned phase=0;
            if (!std::memcmp(cfg.video.cfa,"GBRG",4)) phase=1;
            else if (!std::memcmp(cfg.video.cfa,"GRBG",4)) phase=2;
            else if (!std::memcmp(cfg.video.cfa,"BGGR",4)) phase=3;
            p.pixel_format=formats[phase][(cfg.video.sample_bits-12)/2];
            p.mem_alloc=cfg.workspace_bytes ? workspace_alloc : std::malloc;
            p.mem_free=cfg.workspace_bytes ? workspace_free : std::free;
            const bool multi_worker = (encoders.size() > 1);
            std::vector<uint8_t> worker_scratch;
            for (;;) {
                size_t index;
                {
                    std::unique_lock<std::mutex> lock(mutex);
                    changed.wait(lock,[&]{ return stats.error || closing || !raw_queue.empty(); });
                    if (stats.error || (closing && raw_queue.empty())) break;
                    index=raw_queue.front(); raw_queue.erase(raw_queue.begin()); owned=index;
                }
                Slot &slot=slots[index];
                size_t raw_size=size_t(cfg.video.width)*cfg.video.height*2;
                bool is_bl01=!std::memcmp(codec,"BL01",4);
                bool is_an01=!std::memcmp(codec,"AN01",4);
                bool is_an02=!std::memcmp(codec,"AN02",4);
                bool is_an03=!std::memcmp(codec,"AN03",4);
                bool okay=false;
                auto start=Clock::now();
                if (is_bl01 || is_an01 || is_an02 || is_an03) {
                    size_t max_bytes=is_an03
                        ? gpr_bayer_an03_max_bytes(cfg.video.width,cfg.video.height,cfg.video.sample_bits)
                        : (is_an02
                            ? gpr_bayer_an02_max_bytes(cfg.video.width,cfg.video.height,cfg.video.sample_bits)
                            : (is_an01
                                ? gpr_bayer_anscombe_max_bytes(cfg.video.width,cfg.video.height,cfg.video.sample_bits)
                                : gpr_bayer_lossless_max_bytes(cfg.video.width,cfg.video.height,cfg.video.sample_bits)));
                    if (max_bytes) {
                        if (worker_scratch.size() < max_bytes) worker_scratch.resize(max_bytes);
                        uint8_t *buf = worker_scratch.data();
                        size_t coded_size=0;
                        int enc_err=GPR_BL_NOMEM;
                        if (buf) {
                            if (is_an01 || is_an02 || is_an03) {
                                gpr_anscombe_params ap;
                                if (slot.has_anscombe) ap = slot.anscombe;
                                else gpr_anscombe_default_params(cfg.video.sample_bits,&ap);
                                uint32_t cfa_idx = (!std::memcmp(cfg.video.cfa,"GBRG",4)) ? 1U :
                                                   (!std::memcmp(cfg.video.cfa,"GRBG",4)) ? 2U :
                                                   (!std::memcmp(cfg.video.cfa,"BGGR",4)) ? 3U : 0U;
                                if (is_an03) {
                                    enc_err = gpr_bayer_an03_encode_ex(
                                        reinterpret_cast<const uint16_t *>(slot.input),
                                        cfg.video.width,cfg.video.height,cfg.video.sample_bits,
                                        cfa_idx,an03_caq_mode,&ap,buf,max_bytes,&coded_size,
                                        multi_worker ? 1 : 0);
                                } else if (is_an02) {
                                    enc_err = multi_worker
                                        ? gpr_bayer_an02_encode_st(
                                            reinterpret_cast<const uint16_t *>(slot.input),
                                            cfg.video.width,cfg.video.height,cfg.video.sample_bits,
                                            &ap,buf,max_bytes,&coded_size)
                                        : gpr_bayer_an02_encode(
                                            reinterpret_cast<const uint16_t *>(slot.input),
                                            cfg.video.width,cfg.video.height,cfg.video.sample_bits,
                                            &ap,buf,max_bytes,&coded_size);
                                } else {
                                    enc_err = gpr_bayer_anscombe_encode(
                                        reinterpret_cast<const uint16_t *>(slot.input),
                                        cfg.video.width,cfg.video.height,cfg.video.sample_bits,
                                        &ap,buf,max_bytes,&coded_size);
                                }
                            } else {
                                enc_err=gpr_bayer_lossless_encode(
                                    reinterpret_cast<const uint16_t *>(slot.input),
                                    cfg.video.width,cfg.video.height,cfg.video.sample_bits,
                                    buf,max_bytes,&coded_size);
                            }
                        }
                        slot.encode_ns=elapsed(start);
                        okay=(enc_err==0 && coded_size>0 && coded_size<=max_bytes);
                        if (okay) {
                            uint8_t *copy_buf=static_cast<uint8_t *>(std::malloc(coded_size));
                            if (copy_buf) {
                                std::memcpy(copy_buf, buf, coded_size);
                                slot.encoded.reset(copy_buf);
                                slot.payload_crc=gpr_gvid_crc32(0,copy_buf,coded_size);
                                std::vector<uint8_t>().swap(slot.payload);
                                slot.payload_size=coded_size;
                            } else {
                                okay=false;
                            }
                        }
                    } else {
                        slot.encode_ns=elapsed(start);
                    }
                    release_input(slot);
                } else {
                size_t payload_bound=raw_size+raw_size/2+1024*1024;
                gpr_buffer input={const_cast<uint8_t *>(slot.input),raw_size}, compressed={nullptr,0};
                CODEC_ERROR error;
                PreviewContext context={this,&slot};
                if (preview_rows) error=vc5_encoder_process_with_preview_rows(&p,&input,
                    &compressed,nullptr,row_coefficients,&context);
                else error=vc5_encoder_process_with_preview(&p,&input,&compressed,nullptr,
                    preview ? coefficients:nullptr,&context);
                // Keep codec output owned even if allocating the queued copy
                // throws. It must be freed before resetting the codec arena.
                std::unique_ptr<void,decltype(p.mem_free)> output(compressed.buffer,p.mem_free);
                slot.encode_ns=elapsed(start);
                okay=!error && compressed.buffer && compressed.size && compressed.size<=payload_bound;
                if (okay) {
                    if (!cfg.workspace_bytes || workspace.detach(compressed.buffer)) {
                        // The storage worker owns the standalone codec output
                        // until completion/discard, independent of arena reset.
                        slot.encoded.reset(static_cast<uint8_t *>(output.release()));
                        slot.payload_crc=gpr_gvid_crc32(0,slot.encoded.get(),compressed.size);
                        std::vector<uint8_t>().swap(slot.payload);
                    } else {
                        // Arena slices expire at reset and still need a copy.
                        // Exact growth avoids vector expansion past the bound.
                        if (compressed.size>slot.payload.size()) {
                            std::vector<uint8_t> grown(compressed.size);
                            slot.payload.swap(grown);
                        }
                        slot.payload_crc=copy_and_crc32(slot.payload.data(),compressed.buffer,compressed.size);
                    }
                    slot.payload_size=compressed.size;
                }
                output.reset();
                workspace.reset();
                release_input(slot);
                }
                if (okay && encoded) {
                    gpr_capture_encoded_frame frame={slot.index,slot.timestamp,slot.encode_ns,
                        slot.payload_data(),slot.payload_size};
                    encoded(encoded_user,&frame);
                }
                gpr_capture_encoder_wait_fn wait=nullptr;void *wait_user=nullptr;
                uint64_t frame_index=slot.index;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    stats.workspace_peak_bytes=workspace.peak;
                    stats.workspace_fallback_peak_bytes=workspace.fallback_peak;
                    if (!okay) fail_locked(GPR_CAPTURE_CODEC);
                    if (stats.error) { release_locked(index,true); owned=SIZE_MAX; break; }
                    ++stats.encoded; stats.encode_ns+=slot.encode_ns;
                    ready_encoded[slot.index]=index; owned=SIZE_MAX; changed.notify_all();
                    wait=encoder_wait;wait_user=encoder_wait_user;
                    encoder_wait_active=wait!=nullptr;
                }
                if (wait) {
                    wait(wait_user,frame_index);
                    std::lock_guard<std::mutex> lock(mutex);encoder_wait_active=false;changed.notify_all();
                }
            }
        } catch (...) {
            std::lock_guard<std::mutex> lock(mutex);
            encoder_wait_active=false;
            fail_locked(GPR_CAPTURE_NOMEM);
        }
        // All callbacks happen on this worker, including leases discarded by
        // writer failure/cancel. Keep slots owned until callbacks have returned.
        for (;;) {
            size_t index=owned; owned=SIZE_MAX;
            if (index==SIZE_MAX) {
                std::lock_guard<std::mutex> lock(mutex);
                if (raw_queue.empty()) break;
                index=raw_queue.front(); raw_queue.erase(raw_queue.begin());
            }
            try { release_input(slots[index]); }
            catch (...) { fail(GPR_CAPTURE_INVALID); }
            std::lock_guard<std::mutex> lock(mutex);
            release_locked(index,true);
        }
        current_workspace=nullptr;
        std::lock_guard<std::mutex> lock(mutex);
        if (active_encoders > 0) --active_encoders;
        if (active_encoders == 0) encoder_done=true;
        changed.notify_all();
    }
    bool emit(const void *p, size_t n, uint32_t *crc) {
        if (!n) return true;
        if (callbacks.write(callbacks.user,static_cast<const uint8_t *>(p),n)) return false;
        if (crc) *crc=gpr_gvid_crc32(*crc,p,n);
        return true;
    }
    void write_loop() noexcept {
        size_t owned=SIZE_MAX;
        bool owned_written=false;
        try {
            uint8_t header[64]; uint32_t crc=0;
            if (gpr_gvid_write_header_codec(header,&cfg.video,codec,metadata.data(),metadata.size()) ||
                !emit(header,64,&crc) || !emit(metadata.data(),metadata.size(),&crc)) {
                fail(GPR_CAPTURE_WRITER);
            } else {
                uint64_t count=0, timestamp=0, payload_bytes=0;
                for (;;) {
                    {
                        std::unique_lock<std::mutex> lock(mutex);
                        changed.wait(lock,[&]{
                            return stats.error ||
                                   ready_encoded.find(next_write_index) != ready_encoded.end() ||
                                   (encoder_done && ready_encoded.empty());
                        });
                        if (stats.error) break;
                        auto it = ready_encoded.find(next_write_index);
                        if (it == ready_encoded.end()) {
                            if (encoder_done) {
                                lock.unlock();
                                uint8_t end[48]; gpr_gvid_write_end(end,count,timestamp,payload_bytes,crc);
                                if (!emit(end,48,nullptr)) fail(GPR_CAPTURE_WRITER);
                                break;
                            }
                            continue;
                        }
                        owned=it->second; ready_encoded.erase(it); ++next_write_index; owned_written=false;
                    }
                    Slot &slot=slots[owned];
                    auto start=Clock::now(); uint8_t frame[48];
                    bool okay=!gpr_gvid_write_frame_with_crc(frame,slot.index,slot.timestamp,
                        slot.payload_size,slot.payload_crc,slot.metadata.data(),slot.metadata.size()) &&
                        emit(frame,48,&crc) && emit(slot.metadata.data(),slot.metadata.size(),&crc) &&
                        emit(slot.payload_data(),slot.payload_size,nullptr);
                    // Reuse the cache-hot payload checksum computed during encode copy
                    // rather than scanning the multi-MB payload again on the writer thread.
                    if (okay) {
                        crc=uint32_t(crc32_combine(crc,slot.payload_crc,z_off_t(slot.payload_size)));
                    }
                    uint64_t write_ns=elapsed(start);
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        if (!okay) fail_locked(GPR_CAPTURE_WRITER);
                        if (okay) {
                            ++stats.written; stats.payload_bytes+=slot.payload_size; stats.write_ns+=write_ns;
                            owned_written=true;
                            ++count; timestamp=slot.timestamp; payload_bytes+=slot.payload_size;
                        }
                    }
                    if (okay && callbacks.complete) {
                        gpr_capture_completion result={slot.index,slot.timestamp,slot.payload_size,slot.encode_ns,write_ns};
                        callbacks.complete(callbacks.user,&result);
                    }
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        release_locked(owned,!okay); owned=SIZE_MAX;
                        if (stats.error) break;
                    }
                }
            }
        } catch (...) {
            std::lock_guard<std::mutex> lock(mutex);
            fail_locked(GPR_CAPTURE_WRITER);
            if (owned!=SIZE_MAX) release_locked(owned,!owned_written);
        }
        std::lock_guard<std::mutex> lock(mutex);
        writer_done=true; changed.notify_all();
    }
};

extern "C" int gpr_capture_create(const gpr_capture_config *cfg,
                                    const gpr_capture_callbacks *cb, gpr_capture **out) {
    return gpr_capture_create_with_observer(cfg,cb,nullptr,nullptr,out);
}
extern "C" int gpr_capture_create_with_observer(const gpr_capture_config *cfg,
    const gpr_capture_callbacks *cb,gpr_capture_encoded_fn encoded,void *encoded_user,gpr_capture **out) {
    return gpr_capture_create_with_encoder_preview(cfg,cb,encoded,encoded_user,nullptr,nullptr,out);
}
static int create_capture(const gpr_capture_config *cfg, const char codec[4],
    const gpr_capture_callbacks *cb,gpr_capture_encoded_fn encoded,void *encoded_user,
    gpr_capture_preview_fn preview,void *preview_user,
    gpr_capture_preview_row_fn rows,void *row_user,gpr_capture **out) {
    if (!out || !codec) return GPR_CAPTURE_INVALID;
    *out=nullptr;
    uint8_t header[64];
    if (!cfg || !cb || !cb->write || !cfg->max_inflight || cfg->max_inflight>16 ||
        cfg->video.width<48 || cfg->video.height<48 ||
        cfg->stride_bytes<size_t(cfg->video.width)*2 || cfg->stride_bytes>INT32_MAX ||
        cfg->workspace_bytes>size_t(2048)*1024*1024 ||
        gpr_gvid_write_header_codec(header,&cfg->video,codec,cfg->metadata,cfg->metadata_size)) return GPR_CAPTURE_INVALID;
    if ((!std::memcmp(codec,"BL01",4) || !std::memcmp(codec,"AN01",4) || !std::memcmp(codec,"AN02",4) || !std::memcmp(codec,"AN03",4)) && (preview || rows)) return GPR_CAPTURE_INVALID;
    try {
        std::unique_ptr<gpr_capture> capture(new gpr_capture(*cfg,*cb));
        std::memcpy(capture->codec,codec,4);
        capture->encoded=encoded;capture->encoded_user=encoded_user;
        capture->preview=preview;capture->preview_user=preview_user;
        capture->preview_rows=rows;capture->preview_row_user=row_user;
        bool parallel_codec = (!std::memcmp(codec,"AN02",4) || !std::memcmp(codec,"AN03",4)) && !encoded;
        size_t hw_cores = std::max<size_t>(1, std::thread::hardware_concurrency());
        size_t n_workers = parallel_codec ? std::min<size_t>(4, std::min<size_t>(cfg->max_inflight, hw_cores)) : 1;
        capture->active_encoders = n_workers;
        capture->encoders.reserve(n_workers);
        try {
            for (size_t w = 0; w < n_workers; ++w)
                capture->encoders.emplace_back(&gpr_capture::encode_loop, capture.get());
            capture->writer=std::thread(&gpr_capture::write_loop,capture.get());
        } catch (...) {
            capture->fail(GPR_CAPTURE_NOMEM);
            for (auto &t : capture->encoders) if (t.joinable()) t.join();
            throw;
        }
        *out=capture.release(); return GPR_CAPTURE_OK;
    } catch (...) { return GPR_CAPTURE_NOMEM; }
}
extern "C" int gpr_capture_create_with_codec(const gpr_capture_config *cfg, const char codec[4],
    const gpr_capture_callbacks *cb, gpr_capture **out) {
    return create_capture(cfg,codec,cb,nullptr,nullptr,nullptr,nullptr,nullptr,nullptr,out);
}
extern "C" int gpr_capture_create_with_encoder_preview(const gpr_capture_config *cfg,
    const gpr_capture_callbacks *cb,gpr_capture_encoded_fn encoded,void *encoded_user,
    gpr_capture_preview_fn preview,void *preview_user,gpr_capture **out) {
    return create_capture(cfg,"VC5\0",cb,encoded,encoded_user,preview,preview_user,nullptr,nullptr,out);
}
extern "C" int gpr_capture_create_with_encoder_rows(const gpr_capture_config *cfg,
    const gpr_capture_callbacks *cb,gpr_capture_encoded_fn encoded,void *encoded_user,
    gpr_capture_preview_row_fn rows,void *row_user,gpr_capture **out) {
    return create_capture(cfg,"VC5\0",cb,encoded,encoded_user,nullptr,nullptr,rows,row_user,out);
}
extern "C" int gpr_capture_set_an03_caq(gpr_capture *c, uint32_t caq_mode) {
    if (!c || caq_mode > GPR_AN03_CAQ_HIGH) return GPR_CAPTURE_INVALID;
    std::lock_guard<std::mutex> lock(c->mutex);
    if (c->closing || c->stats.submitted > 0) return GPR_CAPTURE_CLOSED;
    c->an03_caq_mode = caq_mode;
    return GPR_CAPTURE_OK;
}
extern "C" int gpr_capture_submit_anscombe(gpr_capture *c,const gpr_capture_frame *frame,
                                           const gpr_anscombe_params *anscombe,uint32_t timeout_ms) {
    if (!c || !frame || !frame->data || frame->metadata_size>GPR_GVID_METADATA_LIMIT ||
        (frame->metadata_size && !frame->metadata) ||
        (frame->release && c->cfg.stride_bytes!=size_t(c->cfg.video.width)*2) ||
        frame->size_bytes < uint64_t(c->cfg.stride_bytes)*(c->cfg.video.height-1)+size_t(c->cfg.video.width)*2)
        return GPR_CAPTURE_INVALID;
    if (anscombe) {
        uint32_t max_val = (c->cfg.video.sample_bits == 16) ? 65535U : ((1U << c->cfg.video.sample_bits) - 1U);
        if (anscombe->white_level <= anscombe->black_level || anscombe->white_level > max_val ||
            !(anscombe->gain_alpha > 0.0f) || !(anscombe->read_sigma > 0.0f) || !(anscombe->step_sigma > 0.0f))
            return GPR_CAPTURE_INVALID;
    }
    try {
        auto deadline=Clock::now()+std::chrono::milliseconds(timeout_ms);
        std::unique_lock<std::timed_mutex> submission(c->submission,std::defer_lock);
        if (timeout_ms==UINT32_MAX) submission.lock();
        else if (!submission.try_lock_until(deadline)) return GPR_CAPTURE_BUSY;
        std::unique_lock<std::mutex> lock(c->mutex);
        if (c->stats.error) return c->stats.error;
        if (c->closing) return GPR_CAPTURE_CLOSED;
        if (frame->index!=c->next_index || (c->next_index && frame->timestamp_ns<=c->last_timestamp))
            return GPR_CAPTURE_INVALID;
        auto wait_begin=Clock::now();
        auto ready=[&]{ return c->stats.error || c->closing || !c->available.empty(); };
        if (timeout_ms==UINT32_MAX) c->changed.wait(lock,ready);
        else if (!c->changed.wait_until(lock,deadline,ready)) return GPR_CAPTURE_BUSY;
        c->stats.submit_wait_ns+=elapsed(wait_begin);
        if (c->stats.error) return c->stats.error;
        if (c->closing) return GPR_CAPTURE_CLOSED;
        size_t index=c->available.back();
        Slot &slot=c->slots[index];
        size_t row_bytes=size_t(c->cfg.video.width)*2;
        // Allocate before accepting ownership: allocation failure must not
        // consume a slot or invoke the rejected caller's lease callback.
        if (!frame->release) slot.raw.resize(row_bytes*c->cfg.video.height);
        else std::vector<uint8_t>().swap(slot.raw);
        c->available.pop_back();
        ++c->stats.inflight;
        c->stats.inflight_high_water=std::max(c->stats.inflight_high_water,c->stats.inflight);
        // Copy under the mutex: cancel/finish
        // observe a completely owned frame. Storage callbacks never hold it.
        const uint8_t *source=static_cast<const uint8_t *>(frame->data);
        if (frame->release) slot.input=source;
        else {
            for (uint32_t y=0;y<c->cfg.video.height;++y)
                std::memcpy(slot.raw.data()+y*row_bytes,source+size_t(y)*c->cfg.stride_bytes,row_bytes);
            slot.input=slot.raw.data();
        }
        slot.release=frame->release; slot.release_user=frame->release_user;
        slot.has_anscombe=(anscombe!=nullptr);
        if (anscombe) slot.anscombe=*anscombe;
        slot.metadata.resize(frame->metadata_size);
        if (frame->metadata_size) std::memcpy(slot.metadata.data(),frame->metadata,frame->metadata_size);
        slot.index=frame->index; slot.timestamp=frame->timestamp_ns;
        ++c->next_index; c->last_timestamp=frame->timestamp_ns;
        ++c->stats.submitted; c->raw_queue.push_back(index); c->changed.notify_all();
        return GPR_CAPTURE_OK;
    } catch (...) { c->fail(GPR_CAPTURE_NOMEM); return GPR_CAPTURE_NOMEM; }
}
extern "C" int gpr_capture_submit(gpr_capture *c,const gpr_capture_frame *frame,uint32_t timeout_ms) {
    return gpr_capture_submit_anscombe(c,frame,nullptr,timeout_ms);
}
extern "C" int gpr_capture_set_encoder_wait(gpr_capture *c,gpr_capture_encoder_wait_fn wait,void *user) {
    if (!c) return GPR_CAPTURE_INVALID;
    std::lock_guard<std::mutex> lock(c->mutex);
    if (c->stats.submitted || c->closing) return GPR_CAPTURE_CLOSED;
    c->encoder_wait=wait;c->encoder_wait_user=user;return 0;
}
extern "C" int gpr_capture_flush(gpr_capture *c) {
    if (!c) return GPR_CAPTURE_INVALID;
    std::lock_guard<std::timed_mutex> submission(c->submission);
    std::unique_lock<std::mutex> lock(c->mutex);
    c->changed.wait(lock,[&]{ return c->stats.inflight==0 && !c->encoder_wait_active; });
    return c->stats.error;
}
extern "C" int gpr_capture_finish(gpr_capture *c) {
    if (!c) return GPR_CAPTURE_INVALID;
    std::lock_guard<std::timed_mutex> submission(c->submission);
    std::unique_lock<std::mutex> lock(c->mutex);
    c->closing=true; c->changed.notify_all();
    c->changed.wait(lock,[&]{ return c->encoder_done && c->writer_done; });
    return c->stats.error;
}
extern "C" void gpr_capture_cancel(gpr_capture *c) { if (c) c->fail(GPR_CAPTURE_CANCELLED); }
extern "C" void gpr_capture_destroy(gpr_capture *c) {
    if (!c) return;
    gpr_capture_finish(c);
    for (auto &t : c->encoders) if (t.joinable()) t.join();
    if (c->writer.joinable()) c->writer.join();
    delete c;
}
extern "C" int gpr_capture_get_stats(gpr_capture *c,gpr_capture_stats *out) {
    if (!c || !out) return GPR_CAPTURE_INVALID;
    std::lock_guard<std::mutex> lock(c->mutex); *out=c->stats; return 0;
}
