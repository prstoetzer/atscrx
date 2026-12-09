#include "isobmff.h"

#include <cstring>

namespace atscrx {

namespace {

uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
uint16_t be16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }
uint64_t be64(const uint8_t* p) { return (uint64_t)be32(p) << 32 | be32(p + 4); }

struct Box {
    std::string type;
    const uint8_t* body = nullptr;  // after the header
    size_t size = 0;                // body size
    size_t start = 0;               // offset of the box in the buffer passed to children()
};

// The boxes directly inside [p, p+n).
std::vector<Box> children(const uint8_t* p, size_t n) {
    std::vector<Box> out;
    size_t off = 0;
    while (off + 8 <= n) {
        std::string type;
        size_t hs = 0;
        size_t sz = mp4_box(p + off, n - off, &type, &hs);
        if (!sz) break;
        Box b;
        b.type = type;
        b.body = p + off + hs;
        b.size = sz - hs;
        b.start = off;
        out.push_back(b);
        off += sz;
    }
    return out;
}

const Box* find(const std::vector<Box>& v, const char* type) {
    for (auto& b : v)
        if (b.type == type) return &b;
    return nullptr;
}

void parse_sample_entry(const uint8_t* p, size_t n, Mp4Track& t) {
    // stsd: version/flags, entry_count, then entries
    if (n < 8) return;
    const uint8_t* e = p + 8;
    size_t en = n - 8;
    std::string type;
    size_t hs = 0;
    size_t esz = mp4_box(e, en, &type, &hs);
    if (!esz) return;
    t.codec = type;
    if (t.handler != "soun" || esz < 36) return;
    // AudioSampleEntry: 6 reserved, data_reference_index, then (QuickTime) version
    const uint8_t* a = e + 8;
    const uint16_t version = be16(a + 8);
    t.channels = be16(a + 16);
    t.sample_rate = (int)(be32(a + 24) >> 16);
    size_t child = 36 + (version == 1 ? 16 : version == 2 ? 36 : 0);
    if (child < esz) {
        for (auto& c : children(e + child, esz - child))
            if (c.type == "dac4" || c.type == "esds" || c.type == "dac3" || c.type == "dec3")
                t.config.assign(c.body, c.body + c.size);
    }
}

// Samples of a non-fragmented track from its sample tables.
std::vector<Mp4Sample> samples_from_stbl(const Box& stbl) {
    std::vector<Mp4Sample> out;
    auto st = children(stbl.body, stbl.size);
    const Box* stsz = find(st, "stsz");
    const Box* stco = find(st, "stco");
    const Box* co64 = find(st, "co64");
    const Box* stsc = find(st, "stsc");
    const Box* stts = find(st, "stts");
    if (!stsz || !(stco || co64) || !stsc || stsz->size < 12) return out;
    const uint32_t fixed = be32(stsz->body + 4), count = be32(stsz->body + 8);
    if (!fixed && stsz->size < 12 + 4ull * count) return out;
    out.resize(count);
    for (uint32_t i = 0; i < count; i++) out[i].size = fixed ? fixed : be32(stsz->body + 12 + 4 * i);
    // chunk offsets
    std::vector<uint64_t> chunks;
    if (co64) {
        uint32_t nc = be32(co64->body + 4);
        for (uint32_t i = 0; i < nc && 8 + 8ull * (i + 1) <= co64->size; i++) chunks.push_back(be64(co64->body + 8 + 8 * i));
    } else {
        uint32_t nc = be32(stco->body + 4);
        for (uint32_t i = 0; i < nc && 8 + 4ull * (i + 1) <= stco->size; i++) chunks.push_back(be32(stco->body + 8 + 4 * i));
    }
    // samples per chunk
    const uint32_t ne = be32(stsc->body + 4);
    uint32_t s = 0;
    for (uint32_t e = 0; e < ne && 8 + 12ull * (e + 1) <= stsc->size; e++) {
        uint32_t first = be32(stsc->body + 8 + 12 * e);
        uint32_t per = be32(stsc->body + 8 + 12 * e + 4);
        uint32_t last = e + 1 < ne ? be32(stsc->body + 8 + 12 * (e + 1)) : (uint32_t)chunks.size() + 1;
        for (uint32_t c = first; c < last && c <= chunks.size(); c++) {
            uint64_t off = chunks[c - 1];
            for (uint32_t k = 0; k < per && s < count; k++, s++) {
                out[s].offset = (size_t)off;
                off += out[s].size;
            }
        }
    }
    out.resize(s);
    // timing
    if (stts) {
        uint32_t ne2 = be32(stts->body + 4), i = 0;
        int64_t t = 0;
        for (uint32_t e = 0; e < ne2 && 8 + 8ull * (e + 1) <= stts->size; e++) {
            uint32_t cnt = be32(stts->body + 8 + 8 * e), delta = be32(stts->body + 12 + 8 * e);
            for (uint32_t k = 0; k < cnt && i < out.size(); k++, i++) {
                out[i].dts = t;
                out[i].duration = delta;
                t += delta;
            }
        }
    }
    return out;
}

}  // namespace

size_t mp4_box(const uint8_t* p, size_t n, std::string* type, size_t* header_size) {
    if (n < 8) return 0;
    uint64_t sz = be32(p);
    size_t hs = 8;
    if (sz == 1) {
        if (n < 16) return 0;
        sz = be64(p + 8);
        hs = 16;
    } else if (sz == 0) {
        sz = n;
    }
    if (sz < hs || sz > n) return 0;
    if (type) type->assign((const char*)p + 4, 4);
    if (header_size) *header_size = hs;
    return (size_t)sz;
}

std::vector<Mp4Track> mp4_parse_moov(const uint8_t* p, size_t n) {
    std::vector<Mp4Track> tracks;
    auto top = children(p, n);
    const Box* moov = find(top, "moov");
    if (!moov) return tracks;
    auto mv = children(moov->body, moov->size);
    for (auto& tb : mv) {
        if (tb.type != "trak") continue;
        Mp4Track t;
        auto tr = children(tb.body, tb.size);
        if (const Box* tkhd = find(tr, "tkhd"))
            if (tkhd->size >= 24) t.id = be32(tkhd->body + (tkhd->body[0] == 1 ? 20 : 12));
        const Box* mdia = find(tr, "mdia");
        if (!mdia) continue;
        auto md = children(mdia->body, mdia->size);
        if (const Box* mdhd = find(md, "mdhd"))
            if (mdhd->size >= 24) t.timescale = be32(mdhd->body + (mdhd->body[0] == 1 ? 20 : 12));
        if (const Box* hdlr = find(md, "hdlr"))
            if (hdlr->size >= 12) t.handler.assign((const char*)hdlr->body + 8, 4);
        if (const Box* minf = find(md, "minf")) {
            auto mi = children(minf->body, minf->size);
            if (const Box* stbl = find(mi, "stbl")) {
                auto st = children(stbl->body, stbl->size);
                if (const Box* stsd = find(st, "stsd")) parse_sample_entry(stsd->body, stsd->size, t);
            }
        }
        tracks.push_back(t);
    }
    if (const Box* mvex = find(mv, "mvex"))
        for (auto& b : children(mvex->body, mvex->size))
            if (b.type == "trex" && b.size >= 24) {
                uint32_t id = be32(b.body + 4);
                for (auto& t : tracks)
                    if (t.id == id) {
                        t.default_duration = be32(b.body + 12);
                        t.default_size = be32(b.body + 16);
                    }
            }
    return tracks;
}

std::vector<Mp4Sample> mp4_samples(const uint8_t* p, size_t n, const Mp4Track& track) {
    std::vector<Mp4Sample> out;
    auto top = children(p, n);
    bool fragmented = false;
    int64_t next_dts = 0;
    for (auto& mb : top) {
        if (mb.type != "moof") continue;
        fragmented = true;
        const size_t moof_start = mb.start;
        for (auto& tf : children(mb.body, mb.size)) {
            if (tf.type != "traf") continue;
            auto tc = children(tf.body, tf.size);
            const Box* tfhd = find(tc, "tfhd");
            if (!tfhd || tfhd->size < 8) continue;
            const uint32_t fl = be32(tfhd->body) & 0xffffff;
            const uint32_t id = be32(tfhd->body + 4);
            if (track.id && id != track.id) continue;
            size_t q = 8;
            uint64_t base = moof_start;
            uint32_t def_dur = track.default_duration, def_size = track.default_size;
            if (fl & 0x01) {
                if (q + 8 <= tfhd->size) base = be64(tfhd->body + q);
                q += 8;
            }
            if (fl & 0x02) q += 4;
            if (fl & 0x08) {
                if (q + 4 <= tfhd->size) def_dur = be32(tfhd->body + q);
                q += 4;
            }
            if (fl & 0x10) {
                if (q + 4 <= tfhd->size) def_size = be32(tfhd->body + q);
                q += 4;
            }
            if (const Box* tfdt = find(tc, "tfdt"))
                if (tfdt->size >= 8) next_dts = tfdt->body[0] == 1 && tfdt->size >= 12 ? (int64_t)be64(tfdt->body + 4) : be32(tfdt->body + 4);
            for (auto& tr : tc) {
                if (tr.type != "trun" || tr.size < 8) continue;
                const uint32_t tfl = be32(tr.body) & 0xffffff;
                const uint32_t count = be32(tr.body + 4);
                size_t r = 8;
                int64_t data = (int64_t)base;
                if (tfl & 0x01) {
                    if (r + 4 <= tr.size) data += (int32_t)be32(tr.body + r);
                    r += 4;
                }
                if (tfl & 0x04) r += 4;
                const size_t per = ((tfl & 0x100) ? 4 : 0) + ((tfl & 0x200) ? 4 : 0) + ((tfl & 0x400) ? 4 : 0) +
                                   ((tfl & 0x800) ? 4 : 0);
                for (uint32_t i = 0; i < count && r + per <= tr.size; i++) {
                    Mp4Sample s;
                    s.duration = def_dur;
                    s.size = def_size;
                    if (tfl & 0x100) s.duration = be32(tr.body + r), r += 4;
                    if (tfl & 0x200) s.size = be32(tr.body + r), r += 4;
                    if (tfl & 0x400) r += 4;
                    if (tfl & 0x800) r += 4;
                    s.offset = (size_t)data;
                    s.dts = next_dts;
                    data += s.size;
                    next_dts += s.duration;
                    if (s.offset + s.size <= n) out.push_back(s);
                }
            }
        }
    }
    if (fragmented) return out;
    // a whole file: use the sample tables of the matching track
    const Box* moov = find(top, "moov");
    if (!moov) return out;
    for (auto& tb : children(moov->body, moov->size)) {
        if (tb.type != "trak") continue;
        auto tr = children(tb.body, tb.size);
        const Box* tkhd = find(tr, "tkhd");
        uint32_t id = tkhd && tkhd->size >= 24 ? be32(tkhd->body + (tkhd->body[0] == 1 ? 20 : 12)) : 0;
        if (track.id && id != track.id) continue;
        const Box* mdia = find(tr, "mdia");
        if (!mdia) continue;
        auto md = children(mdia->body, mdia->size);
        const Box* minf = find(md, "minf");
        if (!minf) continue;
        auto mi = children(minf->body, minf->size);
        const Box* stbl = find(mi, "stbl");
        if (!stbl) continue;
        for (auto& s : samples_from_stbl(*stbl))
            if (s.offset + s.size <= n) out.push_back(s);
        break;
    }
    return out;
}

}  // namespace atscrx
