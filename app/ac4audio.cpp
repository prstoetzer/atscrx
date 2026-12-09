// SPDX-License-Identifier: GPL-3.0-or-later
#include "ac4audio.h"
#include "applog.h"

#include <cmath>
#include <cstring>

#include "common.h"
#include "flacenc.h"
#include "mkvwriter.h"

#ifdef ATSCRX_HAVE_AC4
#include "ac4.h"
#endif

namespace tv {

#ifdef ATSCRX_HAVE_AC4
bool ac4_supported() { return true; }
#else
bool ac4_supported() { return false; }
#endif

namespace {

// FFmpeg AV_CH_* bit numbers
enum : int {
    FL = 0, FR = 1, FC = 2, LFE = 3, BL = 4, BR = 5, FLC = 6, FRC = 7, BC = 8, SL = 9, SR = 10, TC = 11,
    TFL = 12, TFC = 13, TFR = 14, TBL = 15, TBC = 16, TBR = 17, WL = 31, WR = 32, LFE2 = 35, TSL = 36, TSR = 37,
};

int side_of(int bit) {  // -1 left, 1 right, 0 centre, 2 LFE
    switch (bit) {
        case FL: case BL: case FLC: case SL: case TFL: case TBL: case WL: case TSL: return -1;
        case FR: case BR: case FRC: case SR: case TFR: case TBR: case WR: case TSR: return 1;
        case LFE: case LFE2: return 2;
        default: return 0;
    }
}

std::vector<int> bits_of(uint64_t mask) {
    std::vector<int> b;
    for (int i = 0; i < 64; i++)
        if (mask & (1ULL << i)) b.push_back(i);
    return b;
}

}  // namespace

Ac4Audio::Ac4Audio(std::shared_ptr<LiveStream> out, const std::string& lang) : out_(std::move(out)), lang_(lang) {
#ifdef ATSCRX_HAVE_AC4
    dec_ = ac4dec_open();
    if (!dec_) err_ = "AC-4 decoder could not start";
#endif
}

Ac4Audio::~Ac4Audio() {
#ifdef ATSCRX_HAVE_AC4
    ac4dec_close(dec_);
#endif
}

void Ac4Audio::init_segment(const uint8_t* p, size_t n) {
    for (auto& t : atscrx::mp4_parse_moov(p, n))
        if (t.handler == "soun" || t.codec == "ac-4") {
            track_ = t;
            have_track_ = true;
            break;
        }
    if (have_track_ && !track_.timescale) track_.timescale = 48000;
}

void Ac4Audio::media_segment(const uint8_t* p, size_t n) {
#ifdef ATSCRX_HAVE_AC4
    if (!dec_ || !have_track_) return;
    for (const auto& s : atscrx::mp4_samples(p, n, track_)) {
        Ac4Frame fr;
        int r = ac4dec_decode(dec_, p + s.offset, (int)s.size, &fr);
        if (r < 0) {
            errors_++;
            err_ = ac4dec_last_error(dec_);
            if (err_.find("unsupported") != std::string::npos) unsupported_++;
            if (!logged_err_) {
                logged_err_ = true;
                applog(LL_WARN, "ac4", "frame not decoded: " + err_);
            }
            if (!logged_giveup_ && (failed() || unsupported())) {
                logged_giveup_ = true;
                applog(LL_WARN, "ac4", "giving up on this stream after " + std::to_string(errors_) + " errors: " + err_);
            }
        }
        if (r <= 0) {
            held_.clear();
            // once playing, a frame that could not be decoded (or the wait for
            // the next I-frame after one) becomes silence: the player's
            // audio clock must not skip
            if (live_ && last_nb_ > 0) {
                silence_.assign((size_t)last_nb_, 0.0f);
                std::vector<const float*> z((size_t)ch_, silence_.data());
                decoded(z.data(), ch_, mask_, last_nb_, rate_, (double)s.dts / track_.timescale);
            }
            continue;
        }
        unsupported_ = 0;
        last_nb_ = fr.nb_samples;
        const double t = (double)s.dts / track_.timescale;
        if (live_) {
            decoded(fr.planes, fr.channels, fr.channel_mask, fr.nb_samples, fr.exact_rate, t);
            continue;
        }
        // start the stream on three frames in a row with the same format
        if (!held_.empty() && (held_.back().ch != fr.channels || held_.back().mask != fr.channel_mask ||
                               held_.back().rate != fr.exact_rate || held_.back().nb != fr.nb_samples))
            held_.clear();
        Held h{{}, fr.channels, fr.nb_samples, fr.channel_mask, fr.exact_rate, t};
        for (int c = 0; c < fr.channels; c++) h.pl.emplace_back(fr.planes[c], fr.planes[c] + fr.nb_samples);
        held_.push_back(std::move(h));
        if (held_.size() < 3) continue;
        if (!logged_ok_) {
            logged_ok_ = true;
            applog(LL_INFO, "ac4", "decoding: " + std::to_string(fr.channels) + " channels at " +
                                       std::to_string((int)std::lround(fr.exact_rate)) + " Hz, " +
                                       std::to_string(fr.nb_samples) + " samples per frame");
        }
        for (auto& f : held_) {
            std::vector<const float*> pp;
            for (auto& v : f.pl) pp.push_back(v.data());
            decoded(pp.data(), f.ch, f.mask, f.nb, f.rate, f.t);
        }
        held_.clear();
    }
    flush_clusters();
#else
    (void)p;
    (void)n;
#endif
}

void Ac4Audio::decoded(const float* const* planes, int ch, uint64_t mask, int nb, double rate, double t) {
    frames_++;
    if (!live_) {
        ch_ = ch;
        mask_ = mask;
        rate_ = rate;
        live_ = std::make_unique<atscrx::MkvAudioWriter>(atscrx::MkvAudioWriter::PCM_S16LE, ch_, rate_, lang_);
        auto h = live_->header();
        out_->write(h.data(), h.size());
    }
    // map onto the stream's layout if the presentation changed
    const float* const* use = planes;
    std::vector<const float*> mapped;
    if (ch != ch_ || mask != mask_) {
        map_.assign((size_t)ch_, std::vector<float>((size_t)nb, 0.0f));
        const std::vector<int> dst = bits_of(mask_), src = bits_of(mask);
        int dl = -1, dr = -1, dc = -1;
        for (size_t i = 0; i < dst.size(); i++) {
            if (dst[i] == FL) dl = (int)i;
            if (dst[i] == FR) dr = (int)i;
            if (dst[i] == FC) dc = (int)i;
        }
        for (size_t s = 0; s < src.size() && (int)s < ch; s++) {
            int same = -1;
            for (size_t i = 0; i < dst.size(); i++)
                if (dst[i] == src[s]) same = (int)i;
            auto add = [&](int d, float g) {
                if (d < 0 || d >= ch_) return;
                for (int i = 0; i < nb; i++) map_[(size_t)d][(size_t)i] += g * planes[s][i];
            };
            if (same >= 0) {
                add(same, 1.0f);
                continue;
            }
            const int side = side_of(src[s]);
            if (side == 2) continue;  // LFE has nowhere to go
            if (dl >= 0 && dr >= 0) {
                if (side <= 0) add(dl, 0.7071f);
                if (side >= 0) add(dr, 0.7071f);
            } else if (dc >= 0) {
                add(dc, side == 0 ? 1.0f : 0.5f);
            }
        }
        for (auto& v : map_) mapped.push_back(v.data());
        use = mapped.data();
    }
    live_blocks_.push_back({t, atscrx::MkvAudioWriter::pcm_s16(use, ch_, nb)});

    std::lock_guard<std::mutex> lk(rec_m_);
    if (!rec_) return;
    if (!rec_mkv_) {
        flac_ = std::make_unique<atscrx::FlacEncoder>(ch_, (int)std::lround(rate_), 16);
        rec_mkv_ = std::make_unique<atscrx::MkvAudioWriter>(atscrx::MkvAudioWriter::FLAC, ch_, rate_, lang_,
                                                            flac_->header());
        auto h = rec_mkv_->header();
        rec_(h.data(), h.size());
        rec_samples_ = 0;
    }
    std::vector<std::vector<int32_t>> ip((size_t)ch_, std::vector<int32_t>((size_t)nb));
    std::vector<const int32_t*> ipl;
    for (int c = 0; c < ch_; c++) {
        for (int i = 0; i < nb; i++) {
            long v = std::lrint(use[c][i] * 32768.0f);
            ip[(size_t)c][(size_t)i] = (int32_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
        }
        ipl.push_back(ip[(size_t)c].data());
    }
    rec_blocks_.push_back({t, flac_->encode(ipl.data(), nb, rec_samples_)});
    rec_samples_ += (uint64_t)nb;
}

void Ac4Audio::flush_clusters() {
    // a cluster per segment, split so block offsets stay within the format's range
    auto emit = [](std::vector<PendingBlock>& blocks, atscrx::MkvAudioWriter* w,
                   const std::function<void(const uint8_t*, size_t)>& sink) {
        size_t i = 0;
        while (i < blocks.size()) {
            std::vector<atscrx::MkvAudioWriter::Block> part;
            const double t0 = blocks[i].time;
            while (i < blocks.size() && blocks[i].time - t0 < 2.5) {
                part.push_back({blocks[i].time, std::move(blocks[i].data)});
                i++;
            }
            auto c = w->cluster(part);
            sink(c.data(), c.size());
        }
        blocks.clear();
    };
    if (live_ && !live_blocks_.empty())
        emit(live_blocks_, live_.get(), [this](const uint8_t* p, size_t n) { out_->write(p, n); });
    std::lock_guard<std::mutex> lk(rec_m_);
    if (rec_ && rec_mkv_ && !rec_blocks_.empty()) emit(rec_blocks_, rec_mkv_.get(), rec_);
    rec_blocks_.clear();
}

void Ac4Audio::set_recorder(std::function<void(const uint8_t*, size_t)> rec) {
    std::lock_guard<std::mutex> lk(rec_m_);
    rec_ = std::move(rec);
    rec_mkv_.reset();
    flac_.reset();
    rec_blocks_.clear();
}

bool Ac4Audio::unsupported() const { return unsupported_ >= 3 && frames_ == 0; }
bool Ac4Audio::failed() const { return frames_ == 0 && errors_ >= 30; }
bool Ac4Audio::has_output() const { return live_ != nullptr; }
std::string Ac4Audio::error() const { return err_; }
int Ac4Audio::channels() const { return ch_; }
uint64_t Ac4Audio::frames() const { return frames_; }

}  // namespace tv
