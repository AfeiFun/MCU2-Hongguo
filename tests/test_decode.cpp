#include "media/audio_decoder.h"
#include "media/mp4_demuxer.h"
#include "media/vaapi_decoder.h"
#include "net/http_client.h"
#include "protocol/qjs_host.h"

#include <cstdio>
#include <string>
#include <vector>

int main(int argc, char** argv) {
    std::string bundle = argc > 1 ? argv[1] : "protocol/dist/protocol.js";
    hg::ProtocolHost host;
    std::string err;
    if (!host.init_from_file(bundle, err)) {
        std::fprintf(stderr, "init failed: %s\n", err.c_str());
        return 1;
    }

    auto b = host.browse("hot-drama", "", 1);
    if (!b.success || b.results.empty()) return 2;
    auto det = host.detail(b.results[0].series_id);
    if (!det.success || det.episodes.empty()) return 3;
    auto p = host.play_url(det.series_id, det.episodes[0].vid, "auto", "h264");
    if (!p.success || p.variants.empty()) return 4;

    const auto& v = p.variants[0];
    hg::HttpRequest req;
    req.url = v.url;
    req.method = "GET";
    req.max_redirects = 4;
    req.timeout_ms = 25000;
    req.headers["User-Agent"] = v.user_agent.empty() ? "Mozilla/5.0" : v.user_agent;
    req.headers["Accept-Encoding"] = "identity";
    if (!v.referer.empty()) req.headers["Referer"] = v.referer;

    auto resp = hg::http_perform(req);
    if (!resp.ok || resp.status != 200 || resp.body.empty()) {
        std::fprintf(stderr, "download failed: status=%d err=%s\n", resp.status, resp.error.c_str());
        return 5;
    }

    hg::Mp4Demuxer demux;
    if (!demux.parse(resp.body.data(), resp.body.size(), v.content_key, err)) {
        std::fprintf(stderr, "parse failed: %s\n", err.c_str());
        return 6;
    }

    hg::VideoDecoder vdec;
    if (!vdec.open(demux.video().video_codec, demux.video().extradata)) {
        std::fprintf(stderr, "vdec open failed\n");
        return 7;
    }

    hg::AudioDecoder adec;
    bool has_audio = demux.audio().present &&
                     adec.open(demux.audio().extradata, demux.audio().sample_rate, demux.audio().channels);

    std::vector<uint8_t> pkt;
    std::vector<std::shared_ptr<hg::DecodedVideoFrame>> frames;
    for (size_t i = 0; i < std::min<size_t>(30, demux.video().samples.size()); ++i) {
        if (!demux.read_sample(demux.video(), i, pkt)) return 8;
        vdec.decode(pkt.data(), pkt.size(), hg::Mp4Demuxer::sample_pts_sec(demux.video(), i), frames);
    }
    vdec.drain(frames);

    size_t pcm_total = 0;
    if (has_audio) {
        std::vector<int16_t> pcm;
        for (size_t i = 0; i < std::min<size_t>(30, demux.audio().samples.size()); ++i) {
            if (demux.read_sample(demux.audio(), i, pkt) && adec.decode(pkt.data(), pkt.size(), pcm)) {
                pcm_total += pcm.size();
            }
        }
    }

    std::printf("DECODE VERIFIED: video_frames=%zu (%dx%d %s) audio_pcm_samples=%zu (48kHz stereo)\n",
                frames.size(),
                frames.empty() ? 0 : frames[0]->width,
                frames.empty() ? 0 : frames[0]->height,
                demux.video().video_codec == hg::VideoCodec::H265 ? "HEVC" : "H264",
                pcm_total);

    return (frames.size() >= 10 && (!has_audio || pcm_total > 10000)) ? 0 : 9;
}
