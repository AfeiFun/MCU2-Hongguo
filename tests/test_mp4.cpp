#include "media/mp4_demuxer.h"
#include "net/http_client.h"
#include "protocol/qjs_host.h"

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

int main(int argc, char** argv) {
    std::string bundle = argc > 1 ? argv[1] : "protocol/dist/protocol.js";
    std::string explicit_vid = argc > 2 ? argv[2] : "";
    hg::ProtocolHost host;
    std::string err;
    if (!host.init_from_file(bundle, err)) {
        std::fprintf(stderr, "init failed: %s\n", err.c_str());
        return 1;
    }

    std::string series_id = "";
    std::string vid = explicit_vid;
    std::string title = "explicit-vid";
    if (vid.empty()) {
        auto b = host.browse("hot-drama", "", 1);
        if (!b.success || b.results.empty()) {
            std::fprintf(stderr, "browse failed: %s\n", b.error.c_str());
            return 2;
        }
        series_id = b.results[0].series_id;
        title = b.results[0].title;
        auto det = host.detail(series_id);
        if (!det.success || det.episodes.empty()) {
            std::fprintf(stderr, "detail failed: %s\n", det.error.c_str());
            return 3;
        }
        vid = det.episodes[0].vid;
    }
    auto p = host.play_url(series_id, vid, "auto", "h264");
    if (!p.success || p.variants.empty()) {
        std::fprintf(stderr, "play_url failed: %s\n", p.error.c_str());
        return 4;
    }

    const auto& v = p.variants[0];
    std::printf("Downloading vid=%s [%s] (codec=%s quality=%s encrypted=%s)...\n",
                vid.c_str(), title.c_str(), v.codec.c_str(), v.quality.c_str(),
                v.content_key.empty() ? "no" : "yes");

    hg::HttpRequest req;
    req.url = v.url;
    req.method = "GET";
    req.max_redirects = 4;
    req.timeout_ms = 30000;
    req.headers["User-Agent"] = v.user_agent.empty() ? "Mozilla/5.0" : v.user_agent;
    req.headers["Accept-Encoding"] = "identity";
    if (!v.referer.empty()) req.headers["Referer"] = v.referer;

    auto resp = hg::http_perform(req);
    if (!resp.ok || resp.status != 200 || resp.body.empty()) {
        std::fprintf(stderr, "download failed: status=%d err=%s\n", resp.status, resp.error.c_str());
        return 5;
    }
    std::printf("Downloaded %zu bytes (%.2f MB)\n", resp.body.size(), resp.body.size() / (1024.0 * 1024.0));

    hg::Mp4Demuxer demux;
    if (!demux.parse(resp.body.data(), resp.body.size(), v.content_key, err)) {
        std::fprintf(stderr, "MP4 parse failed: %s\n", err.c_str());
        return 6;
    }

    const auto& vt = demux.video();
    const auto& at = demux.audio();
    std::printf("Parsed MP4 OK: duration=%.2fs\n", demux.duration_sec());
    std::printf("  Video: codec=%s %dx%d samples=%zu extradata=%zuB nalu_len=%d encrypted=%d\n",
                vt.video_codec == hg::VideoCodec::H265 ? "HEVC" : "H264",
                vt.width, vt.height, vt.samples.size(), vt.extradata.size(),
                vt.nalu_length_size, (!vt.samples.empty() && vt.samples[0].encrypted) ? 1 : 0);
    std::printf("  Audio: present=%d %dHz %dch samples=%zu asc=%zuB\n",
                at.present ? 1 : 0, at.sample_rate, at.channels, at.samples.size(), at.extradata.size());
    std::printf("  Tracks: video.duration=%.3fs audio.duration=%.3fs\n",
                vt.duration_sec, at.duration_sec);
    if (!vt.samples.empty()) {
        double min_pts = 1e9, max_pts = -1e9;
        size_t non_monotonic = 0, pts_back = 0;
        for (size_t i = 0; i < vt.samples.size(); ++i) {
            double pts = hg::Mp4Demuxer::sample_pts_sec(vt, i);
            double dts = hg::Mp4Demuxer::sample_dts_sec(vt, i);
            min_pts = std::min(min_pts, pts);
            max_pts = std::max(max_pts, pts);
            if (i && pts < hg::Mp4Demuxer::sample_pts_sec(vt, i - 1)) ++pts_back;
            if (pts < dts || pts < 0) ++non_monotonic;
        }
        std::printf("  Video PTS: first=%.3fs last=%.3fs min=%.3fs max=%.3fs pts_back=%zu bad=%zu\n",
                    hg::Mp4Demuxer::sample_pts_sec(vt, 0),
                    hg::Mp4Demuxer::sample_pts_sec(vt, vt.samples.size() - 1),
                    min_pts, max_pts, pts_back, non_monotonic);
    }
    if (!at.samples.empty()) {
        double first = hg::Mp4Demuxer::sample_pts_sec(at, 0);
        double last = hg::Mp4Demuxer::sample_pts_sec(at, at.samples.size() - 1);
        std::printf("  Audio PTS: first=%.3fs last=%.3fs count=%zu\n",
                    first, last, at.samples.size());
    }

    // Decrypt first 5 video samples and verify valid length-prefixed NALU structure!
    std::vector<uint8_t> sample;
    int valid_nalus = 0;
    for (size_t i = 0; i < std::min<size_t>(5, vt.samples.size()); ++i) {
        if (!demux.read_sample(vt, i, sample)) {
            std::fprintf(stderr, "read video sample %zu failed\n", i);
            return 7;
        }
        size_t pos = 0;
        int nalu_cnt = 0;
        while (pos + 4 <= sample.size()) {
            uint32_t nlen = (uint32_t(sample[pos]) << 24) | (uint32_t(sample[pos + 1]) << 16) |
                            (uint32_t(sample[pos + 2]) << 8) | uint32_t(sample[pos + 3]);
            pos += 4;
            if (nlen == 0 || pos + nlen > sample.size()) {
                nalu_cnt = -1;
                break;
            }
            pos += nlen;
            nalu_cnt++;
        }
        std::printf("  Video sample[%zu]: %zu bytes, pts=%.3fs, key=%d, nalus=%d\n",
                    i, sample.size(), hg::Mp4Demuxer::sample_pts_sec(vt, i),
                    vt.samples[i].is_sync ? 1 : 0, nalu_cnt);
        if (nalu_cnt <= 0) {
            std::fprintf(stderr, "DECRYPTION/NALU CHECK FAILED on sample %zu!\n", i);
            return 8;
        }
        valid_nalus += nalu_cnt;
    }

    std::printf("ALL CHECKS PASSED! Decrypted %d valid NALUs cleanly in memory.\n", valid_nalus);
    return 0;
}
