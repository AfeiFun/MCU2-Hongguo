#include "media/mp4_demuxer.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <openssl/evp.h>

namespace hg {

namespace {

uint16_t rd16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

uint32_t rd32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

uint64_t rd64(const uint8_t* p) {
    return (static_cast<uint64_t>(rd32(p)) << 32) | rd32(p + 4);
}

constexpr uint32_t fourcc(char a, char b, char c, char d) {
    return (static_cast<uint32_t>(static_cast<uint8_t>(a)) << 24) |
           (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 8) |
           static_cast<uint32_t>(static_cast<uint8_t>(d));
}

struct Box {
    uint32_t type = 0;
    size_t off = 0;
    size_t size = 0;
    size_t hdr = 8;
    size_t body_off() const { return off + hdr; }
    size_t body_size() const { return size - hdr; }
};

std::vector<Box> scan_boxes(const uint8_t* data, size_t start, size_t end) {
    std::vector<Box> out;
    size_t off = start;
    while (off + 8 <= end) {
        uint64_t sz = rd32(data + off);
        uint32_t typ = rd32(data + off + 4);
        size_t hdr = 8;
        if (sz == 1) {
            if (off + 16 > end) break;
            sz = rd64(data + off + 8);
            hdr = 16;
        } else if (sz == 0) {
            sz = end - off;
        }
        if (sz < hdr || off + sz > end) break;
        out.push_back(Box{typ, off, static_cast<size_t>(sz), hdr});
        off += static_cast<size_t>(sz);
    }
    return out;
}

const Box* find_box(const std::vector<Box>& boxes, uint32_t type) {
    for (const auto& b : boxes) {
        if (b.type == type) return &b;
    }
    return nullptr;
}

bool parse_hex_key(const std::string& hex, uint8_t out[16]) {
    if (hex.size() != 32) return false;
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (int i = 0; i < 16; ++i) {
        int hi = nibble(hex[i * 2]);
        int lo = nibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

// Parse ISO 14496-1 ESDS box to extract DecoderSpecificInfo (AudioSpecificConfig)
void parse_esds_asc(const uint8_t* p, size_t len, std::vector<uint8_t>& asc) {
    if (len < 4) return;
    size_t pos = 4; // skip version+flags
    auto read_len = [&](size_t& cur) -> size_t {
        size_t val = 0;
        for (int i = 0; i < 4 && cur < len; ++i) {
            uint8_t b = p[cur++];
            val = (val << 7) | (b & 0x7F);
            if ((b & 0x80) == 0) break;
        }
        return val;
    };
    while (pos + 2 <= len) {
        uint8_t tag = p[pos++];
        size_t dlen = read_len(pos);
        if (pos + dlen > len) break;
        if (tag == 0x03) { // ES_DescrTag
            if (dlen < 3) break;
            uint8_t flags = p[pos + 2];
            pos += 3;
            if (flags & 0x80) pos += 2;
            if (flags & 0x40) { if (pos < len) pos += 1 + p[pos]; }
            if (flags & 0x20) pos += 2;
        } else if (tag == 0x04) { // DecoderConfigDescrTag
            if (dlen < 13) break;
            pos += 13;
        } else if (tag == 0x05) { // DecSpecificInfoTag
            asc.assign(p + pos, p + pos + dlen);
            return;
        } else {
            pos += dlen;
        }
    }
}

bool parse_stbl(const uint8_t* data, size_t size, const Box& stbl, bool is_video, Mp4Track& trk) {
    auto boxes = scan_boxes(data, stbl.body_off(), stbl.off + stbl.size);
    const Box* stsd = find_box(boxes, fourcc('s','t','s','d'));
    const Box* stsz = find_box(boxes, fourcc('s','t','s','z'));
    const Box* stsc = find_box(boxes, fourcc('s','t','s','c'));
    const Box* stco = find_box(boxes, fourcc('s','t','c','o'));
    const Box* co64 = find_box(boxes, fourcc('c','o','6','4'));
    const Box* stts = find_box(boxes, fourcc('s','t','t','s'));
    const Box* ctts = find_box(boxes, fourcc('c','t','t','s'));
    const Box* stss = find_box(boxes, fourcc('s','t','s','s'));
    const Box* senc = find_box(boxes, fourcc('s','e','n','c'));
    if (!stsd || !stsz || !stsc || (!stco && !co64) || !stts) return false;

    // 1. stsd: codec & extradata
    if (stsd->body_size() < 16) return false;
    uint32_t entry_count = rd32(data + stsd->body_off() + 4);
    size_t ep = stsd->body_off() + 8;
    for (uint32_t i = 0; i < entry_count && ep + 8 <= stsd->off + stsd->size; ++i) {
        uint32_t esize = rd32(data + ep);
        uint32_t etyp = rd32(data + ep + 4);
        if (esize < 8 || ep + esize > stsd->off + stsd->size) break;

        if (is_video) {
            if (esize < 86) { ep += esize; continue; }
            trk.width = rd16(data + ep + 32);
            trk.height = rd16(data + ep + 34);
            auto sub = scan_boxes(data, ep + 86, ep + esize);
            const Box* avcc = find_box(sub, fourcc('a','v','c','C'));
            const Box* hvcc = find_box(sub, fourcc('h','v','c','C'));
            uint32_t orig_typ = etyp;
            if (etyp == fourcc('e','n','c','v')) {
                if (const Box* sinf = find_box(sub, fourcc('s','i','n','f'))) {
                    auto ssub = scan_boxes(data, sinf->body_off(), sinf->off + sinf->size);
                    if (const Box* frma = find_box(ssub, fourcc('f','r','m','a'))) {
                        if (frma->body_size() >= 4) orig_typ = rd32(data + frma->body_off());
                    }
                }
            }
            if (avcc || orig_typ == fourcc('a','v','c','1') || orig_typ == fourcc('a','v','c','3')) {
                trk.video_codec = VideoCodec::H264;
                if (avcc) {
                    trk.extradata.assign(data + avcc->body_off(), data + avcc->off + avcc->size);
                    if (trk.extradata.size() >= 5) trk.nalu_length_size = (trk.extradata[4] & 0x03) + 1;
                }
            } else if (hvcc || orig_typ == fourcc('h','v','c','1') || orig_typ == fourcc('h','e','v','1')) {
                trk.video_codec = VideoCodec::H265;
                if (hvcc) {
                    trk.extradata.assign(data + hvcc->body_off(), data + hvcc->off + hvcc->size);
                    if (trk.extradata.size() >= 22) trk.nalu_length_size = (trk.extradata[21] & 0x03) + 1;
                }
            }
            if (trk.video_codec != VideoCodec::Unknown) break;
        } else {
            if (esize < 36) { ep += esize; continue; }
            trk.channels = rd16(data + ep + 24);
            trk.sample_rate = rd16(data + ep + 32);
            auto sub = scan_boxes(data, ep + 36, ep + esize);
            if (const Box* esds = find_box(sub, fourcc('e','s','d','s'))) {
                parse_esds_asc(data + esds->body_off(), esds->body_size(), trk.extradata);
            }
            break;
        }
        ep += esize;
    }

    // 2. stsz: sample sizes
    if (stsz->body_size() < 12) return false;
    uint32_t const_sz = rd32(data + stsz->body_off() + 4);
    uint32_t sample_count = rd32(data + stsz->body_off() + 8);
    if (sample_count == 0 || sample_count > 500000) return false;
    if (const_sz == 0 && stsz->body_size() < 12 + static_cast<size_t>(sample_count) * 4) return false;

    trk.samples.resize(sample_count);
    for (uint32_t i = 0; i < sample_count; ++i) {
        trk.samples[i].size = const_sz ? const_sz : rd32(data + stsz->body_off() + 12 + i * 4);
        trk.samples[i].is_sync = !is_video; // audio frames are all sync
    }

    // 3. stco / co64: chunk offsets
    std::vector<uint64_t> chunk_offs;
    if (stco) {
        if (stco->body_size() < 8) return false;
        uint32_t nc = rd32(data + stco->body_off() + 4);
        if (stco->body_size() < 8 + static_cast<size_t>(nc) * 4) return false;
        chunk_offs.resize(nc);
        for (uint32_t i = 0; i < nc; ++i) chunk_offs[i] = rd32(data + stco->body_off() + 8 + i * 4);
    } else {
        if (co64->body_size() < 8) return false;
        uint32_t nc = rd32(data + co64->body_off() + 4);
        if (co64->body_size() < 8 + static_cast<size_t>(nc) * 8) return false;
        chunk_offs.resize(nc);
        for (uint32_t i = 0; i < nc; ++i) chunk_offs[i] = rd64(data + co64->body_off() + 8 + i * 8);
    }

    // 4. stsc: sample-to-chunk
    if (stsc->body_size() < 8) return false;
    uint32_t ns = rd32(data + stsc->body_off() + 4);
    if (stsc->body_size() < 8 + static_cast<size_t>(ns) * 12) return false;
    struct StscRow { uint32_t first_chunk; uint32_t spc; };
    std::vector<StscRow> stsc_rows(ns);
    for (uint32_t i = 0; i < ns; ++i) {
        stsc_rows[i].first_chunk = rd32(data + stsc->body_off() + 8 + i * 12);
        stsc_rows[i].spc = rd32(data + stsc->body_off() + 12 + i * 12);
    }

    size_t si = 0;
    for (size_t ri = 0; ri < stsc_rows.size() && si < sample_count; ++ri) {
        uint32_t fc = stsc_rows[ri].first_chunk;
        uint32_t spc = stsc_rows[ri].spc;
        uint32_t next_fc = (ri + 1 < stsc_rows.size())
            ? stsc_rows[ri + 1].first_chunk
            : static_cast<uint32_t>(chunk_offs.size() + 1);
        if (fc == 0) fc = 1;
        for (uint32_t ci = fc - 1; ci + 1 < next_fc && ci < chunk_offs.size() && si < sample_count; ++ci) {
            uint64_t off = chunk_offs[ci];
            for (uint32_t s = 0; s < spc && si < sample_count; ++s) {
                if (off + trk.samples[si].size > size) return false;
                trk.samples[si].offset = off;
                off += trk.samples[si].size;
                ++si;
            }
        }
    }
    if (si < sample_count) trk.samples.resize(si);

    // 5. stts: decoding timestamps
    if (stts->body_size() >= 8) {
        uint32_t n = rd32(data + stts->body_off() + 4);
        int64_t dts = 0;
        size_t idx = 0;
        for (uint32_t i = 0; i < n && stts->body_off() + 8 + (i + 1) * 8 <= stts->off + stts->size; ++i) {
            uint32_t cnt = rd32(data + stts->body_off() + 8 + i * 8);
            uint32_t delta = rd32(data + stts->body_off() + 12 + i * 8);
            for (uint32_t k = 0; k < cnt && idx < trk.samples.size(); ++k) {
                trk.samples[idx].dts = dts;
                trk.samples[idx].pts = dts;
                dts += delta;
                ++idx;
            }
        }
        if (trk.timescale > 0 && dts > 0) {
            trk.duration_sec = static_cast<double>(dts) / static_cast<double>(trk.timescale);
        }
    }

    // 6. ctts: composition time offsets (PTS = DTS + offset)
    if (ctts && ctts->body_size() >= 8) {
        uint8_t ver = data[ctts->body_off()];
        uint32_t n = rd32(data + ctts->body_off() + 4);
        size_t idx = 0;
        for (uint32_t i = 0; i < n && ctts->body_off() + 8 + (i + 1) * 8 <= ctts->off + ctts->size; ++i) {
            uint32_t cnt = rd32(data + ctts->body_off() + 8 + i * 8);
            uint32_t raw_off = rd32(data + ctts->body_off() + 12 + i * 8);
            int64_t off_val = (ver == 1) ? static_cast<int32_t>(raw_off) : static_cast<int64_t>(raw_off);
            for (uint32_t k = 0; k < cnt && idx < trk.samples.size(); ++k) {
                trk.samples[idx].pts = trk.samples[idx].dts + off_val;
                ++idx;
            }
        }
    }

    // 7. stss: keyframe indices
    if (is_video) {
        if (stss && stss->body_size() >= 8) {
            uint32_t n = rd32(data + stss->body_off() + 4);
            for (uint32_t i = 0; i < n && stss->body_off() + 8 + (i + 1) * 4 <= stss->off + stss->size; ++i) {
                uint32_t snum = rd32(data + stss->body_off() + 8 + i * 4);
                if (snum >= 1 && snum <= trk.samples.size()) {
                    trk.samples[snum - 1].is_sync = true;
                }
            }
        } else {
            for (auto& s : trk.samples) s.is_sync = true;
        }
    }

    // 8. senc: per-sample CENC IVs (Hongguo uses 8-byte IV, flags=0; also handle 16-byte IV)
    if (senc && senc->body_size() >= 8) {
        uint32_t flags = rd32(data + senc->body_off()) & 0x00FFFFFF;
        uint32_t sc = rd32(data + senc->body_off() + 4);
        if (flags == 0 && sc > 0 && sc <= trk.samples.size()) {
            size_t avail = senc->body_size() - 8;
            uint8_t iv_sz = (avail >= static_cast<size_t>(sc) * 16) ? 16 : 8;
            if (avail >= static_cast<size_t>(sc) * iv_sz) {
                const uint8_t* p = data + senc->body_off() + 8;
                for (uint32_t i = 0; i < sc; ++i) {
                    trk.samples[i].encrypted = true;
                    trk.samples[i].iv_size = iv_sz;
                    std::memset(trk.samples[i].iv, 0, 16);
                    std::memcpy(trk.samples[i].iv, p + i * iv_sz, iv_sz);
                }
            }
        }
    }

    trk.present = !trk.samples.empty();
    return trk.present;
}

} // namespace

bool Mp4Demuxer::parse(const uint8_t* data, size_t size, const std::string& cenc_key_hex, std::string& err) {
    data_ = data;
    size_ = size;
    video_ = Mp4Track{};
    audio_ = Mp4Track{};
    duration_sec_ = 0.0;
    has_key_ = false;

    if (!data || size < 32) {
        err = "MP4 buffer too small";
        return false;
    }
    if (!cenc_key_hex.empty()) {
        if (!parse_hex_key(cenc_key_hex, key_)) {
            err = "Invalid CENC key hex";
            return false;
        }
        has_key_ = true;
    }

    auto top = scan_boxes(data, 0, size);
    const Box* moov = find_box(top, fourcc('m','o','o','v'));
    if (!moov) {
        err = "No moov box found in MP4";
        return false;
    }

    auto moov_children = scan_boxes(data, moov->body_off(), moov->off + moov->size);
    for (const auto& b : moov_children) {
        if (b.type != fourcc('t','r','a','k')) continue;
        auto trak_ch = scan_boxes(data, b.body_off(), b.off + b.size);
        const Box* mdia = find_box(trak_ch, fourcc('m','d','i','a'));
        if (!mdia) continue;
        auto mdia_ch = scan_boxes(data, mdia->body_off(), mdia->off + mdia->size);
        const Box* mdhd = find_box(mdia_ch, fourcc('m','d','h','d'));
        const Box* hdlr = find_box(mdia_ch, fourcc('h','d','l','r'));
        const Box* minf = find_box(mdia_ch, fourcc('m','i','n','f'));
        if (!mdhd || !hdlr || !minf || hdlr->body_size() < 12) continue;

        uint32_t handler = rd32(data + hdlr->body_off() + 8);
        bool is_video = (handler == fourcc('v','i','d','e'));
        bool is_audio = (handler == fourcc('s','o','u','n'));
        if (!is_video && !is_audio) continue;

        Mp4Track trk;
        uint8_t mdhd_ver = data[mdhd->body_off()];
        if (mdhd_ver == 1 && mdhd->body_size() >= 32) {
            trk.timescale = rd32(data + mdhd->body_off() + 20);
            uint64_t dur = rd64(data + mdhd->body_off() + 24);
            if (trk.timescale > 0) trk.duration_sec = static_cast<double>(dur) / trk.timescale;
        } else if (mdhd->body_size() >= 20) {
            trk.timescale = rd32(data + mdhd->body_off() + 12);
            uint32_t dur = rd32(data + mdhd->body_off() + 16);
            if (trk.timescale > 0) trk.duration_sec = static_cast<double>(dur) / trk.timescale;
        }

        auto minf_ch = scan_boxes(data, minf->body_off(), minf->off + minf->size);
        const Box* stbl = find_box(minf_ch, fourcc('s','t','b','l'));
        if (!stbl) continue;
        if (!parse_stbl(data, size, *stbl, is_video, trk)) continue;

        if (is_video && !video_.present) {
            video_ = std::move(trk);
        } else if (is_audio && !audio_.present) {
            audio_ = std::move(trk);
        }
    }

    if (!video_.present || video_.video_codec == VideoCodec::Unknown) {
        err = "No playable H.264/HEVC video track found in MP4";
        return false;
    }
    duration_sec_ = std::max(video_.duration_sec, audio_.duration_sec);
    return true;
}

bool Mp4Demuxer::read_sample(const Mp4Track& track, size_t index, std::vector<uint8_t>& out) const {
    if (!data_ || index >= track.samples.size()) return false;
    const auto& s = track.samples[index];
    if (s.offset + s.size > size_) return false;
    out.resize(s.size);
    if (s.size == 0) return true;

    const uint8_t* src = data_ + s.offset;
    if (!s.encrypted || !has_key_) {
        std::memcpy(out.data(), src, s.size);
        return true;
    }

    // CENC AES-128-CTR: 8-byte nonce + 8-byte big-endian block counter starting at 0
    // OpenSSL EVP_aes_128_ctr uses the 16-byte IV directly as initial big-endian counter!
    uint8_t iv16[16];
    std::memcpy(iv16, s.iv, 16);

    EVP_CIPHER_CTX* cctx = EVP_CIPHER_CTX_new();
    if (!cctx) return false;
    int out1 = 0, out2 = 0;
    bool ok = EVP_DecryptInit_ex(cctx, EVP_aes_128_ctr(), nullptr, key_, iv16) == 1 &&
              EVP_DecryptUpdate(cctx, out.data(), &out1, src, static_cast<int>(s.size)) == 1 &&
              EVP_DecryptFinal_ex(cctx, out.data() + out1, &out2) == 1;
    EVP_CIPHER_CTX_free(cctx);
    return ok && static_cast<size_t>(out1 + out2) == s.size;
}

double Mp4Demuxer::sample_pts_sec(const Mp4Track& track, size_t index) {
    if (index >= track.samples.size() || track.timescale == 0) return 0.0;
    return static_cast<double>(track.samples[index].pts) / static_cast<double>(track.timescale);
}

double Mp4Demuxer::sample_dts_sec(const Mp4Track& track, size_t index) {
    if (index >= track.samples.size() || track.timescale == 0) return 0.0;
    return static_cast<double>(track.samples[index].dts) / static_cast<double>(track.timescale);
}

size_t Mp4Demuxer::find_video_keyframe(double target_sec) const {
    if (!video_.present || video_.samples.empty()) return 0;
    int64_t target_ts = static_cast<int64_t>(std::max(0.0, target_sec) * video_.timescale);
    size_t best = 0;
    for (size_t i = 0; i < video_.samples.size(); ++i) {
        if (video_.samples[i].is_sync) {
            if (video_.samples[i].dts <= target_ts) best = i;
            else break;
        }
    }
    return best;
}

size_t Mp4Demuxer::find_audio_sample(double target_sec) const {
    if (!audio_.present || audio_.samples.empty()) return 0;
    int64_t target_ts = static_cast<int64_t>(std::max(0.0, target_sec) * audio_.timescale);
    auto it = std::lower_bound(audio_.samples.begin(), audio_.samples.end(), target_ts,
                               [](const Mp4Track::Sample& s, int64_t ts) { return s.pts < ts; });
    if (it == audio_.samples.end()) return audio_.samples.size() - 1;
    return static_cast<size_t>(it - audio_.samples.begin());
}

} // namespace hg
