#include "common/log.h"
#include "net/http_client.h"
#include "protocol/qjs_host.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>

int main(int argc, char** argv) {
    std::string bundle = argc > 1 ? argv[1] : "protocol/dist/protocol.js";
    hg::ProtocolHost host;
    std::string err;
    if (!host.init_from_file(bundle, err)) {
        std::fprintf(stderr, "INIT FAILED: %s\n", err.c_str());
        return 1;
    }

    std::printf("=== 1. Browse hot-drama ===\n");
    auto b = host.browse("hot-drama", "", 1);
    std::printf("browse success=%d channel=%s count=%zu err=%s\n",
                b.success ? 1 : 0, b.channel.c_str(), b.results.size(), b.error.c_str());
    for (size_t i = 0; i < b.results.size() && i < 5; ++i) {
        const auto& d = b.results[i];
        std::printf("  [%zu] id=%s title=%s eps=%d cover=%s\n",
                    i, d.series_id.c_str(), d.title.c_str(), d.episode_count,
                    d.cover.empty() ? "(none)" : d.cover.substr(0, 60).c_str());
    }
    if (!b.success || b.results.empty()) return 2;

    std::printf("\n=== 2. Search ===\n");
    auto s = host.search("重生", 1);
    std::printf("search success=%d count=%zu err=%s\n",
                s.success ? 1 : 0, s.results.size(), s.error.c_str());
    for (size_t i = 0; i < s.results.size() && i < 3; ++i) {
        std::printf("  [%zu] id=%s title=%s\n", i, s.results[i].series_id.c_str(), s.results[i].title.c_str());
    }

    const auto& pick = b.results[0];
    std::printf("\n=== 3. Detail (%s: %s) ===\n", pick.series_id.c_str(), pick.title.c_str());
    auto det = host.detail(pick.series_id);
    std::printf("detail success=%d title=%s total=%d eps=%zu err=%s\n",
                det.success ? 1 : 0, det.title.c_str(), det.total, det.episodes.size(), det.error.c_str());
    if (!det.success || det.episodes.empty()) return 3;

    const auto& ep = det.episodes[0];
    std::printf("\n=== 4. PlayUrl (ep %d, vid=%s) ===\n", ep.index, ep.vid.c_str());
    auto p = host.play_url(det.series_id, ep.vid, "auto", "h264");
    std::printf("play_url success=%d variants=%zu err=%s\n",
                p.success ? 1 : 0, p.variants.size(), p.error.c_str());
    for (size_t i = 0; i < p.variants.size(); ++i) {
        const auto& v = p.variants[i];
        std::printf("  [%zu] codec=%s quality=%s encrypted=%s source=%s url_len=%zu\n",
                    i, v.codec.c_str(), v.quality.c_str(),
                    v.content_key.empty() ? "no" : "yes",
                    v.source.c_str(), v.url.size());
    }
    if (!p.success || p.variants.empty()) return 4;

    // Verify we can fetch first bytes (HEAD/GET Range) of the media URL (without logging signed URL/key)
    hg::HttpRequest mreq;
    mreq.url = p.variants[0].url;
    mreq.method = "GET";
    mreq.max_redirects = 4;
    mreq.headers["User-Agent"] = p.variants[0].user_agent.empty() ? "Mozilla/5.0" : p.variants[0].user_agent;
    if (!p.variants[0].referer.empty()) mreq.headers["Referer"] = p.variants[0].referer;
    mreq.headers["Range"] = "bytes=0-1023";
    auto mresp = hg::http_perform(mreq);
    std::printf("\n=== 5. Media probe ===\n");
    std::printf("media ok=%d status=%d bytes=%zu err=%s\n",
                mresp.ok ? 1 : 0, mresp.status, mresp.body.size(), mresp.error.c_str());
    if (!(mresp.ok && (mresp.status == 200 || mresp.status == 206) && mresp.body.size() >= 16)) return 5;

    std::printf("\n=== 6. Account QR login entry ===\n");
    auto qr = host.account_start_qr();
    std::printf("account_qr success=%d image=%zu expires=%d err=%s\n",
                qr.success ? 1 : 0, qr.image.size(), qr.expires_in, qr.error.c_str());
    if (!qr.success || qr.image.rfind("data:image/", 0) != 0 || qr.login_id.empty()) return 6;
    auto poll = host.account_poll_qr(qr.login_id);
    std::printf("account_poll success=%d status=%s signed_in=%d err=%s\n",
                poll.success ? 1 : 0, poll.status.c_str(), poll.signed_in ? 1 : 0, poll.error.c_str());
    if (!poll.success || poll.status != "pending") return 7;

    if (det.episodes.size() > 2) {
        std::printf("\n=== 7. Play cancellation recovery ===\n");
        std::atomic<bool> cancel{false};
        std::thread canceler([&]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(60));
            cancel.store(true);
        });
        auto canceled = host.play_url(det.series_id, det.episodes[1].vid, "auto", "h264", &cancel);
        canceler.join();
        std::printf("canceled call success=%d err=%s\n", canceled.success ? 1 : 0, canceled.error.c_str());
        auto next = host.play_url(det.series_id, det.episodes[2].vid, "auto", "h264");
        std::printf("recovery call success=%d variants=%zu err=%s\n",
                    next.success ? 1 : 0, next.variants.size(), next.error.c_str());
        if (!next.success || next.variants.empty()) return 8;

        std::printf("\n=== 8. Concurrent play/prefetch stress ===\n");
        for (int round = 0; round < 6; ++round) {
            hg::PlayUrlResult r1, r2;
            std::atomic<bool> cancel_a{false};
            std::thread a([&]() {
                std::this_thread::sleep_for(std::chrono::milliseconds((round % 3) * 30));
                r1 = host.play_url(det.series_id, det.episodes[round % det.episodes.size()].vid,
                                   "auto", "h264", &cancel_a);
            });
            std::thread b([&]() {
                std::this_thread::sleep_for(std::chrono::milliseconds((round % 2) * 40));
                r2 = host.play_url(det.series_id, det.episodes[(round + 1) % det.episodes.size()].vid,
                                   "auto", "h264", nullptr);
            });
            if (round % 2 == 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                cancel_a.store(true);
            }
            a.join();
            b.join();
            std::printf("round=%d A success=%d err=%s | B success=%d err=%s\n",
                        round, r1.success ? 1 : 0, r1.error.c_str(),
                        r2.success ? 1 : 0, r2.error.c_str());
            if (r2.error == "protocol promise unsettled" || r1.error == "protocol promise unsettled") return 9;
        }
    }
    return 0;
}
