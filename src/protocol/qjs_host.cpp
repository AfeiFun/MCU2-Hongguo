#include "protocol/qjs_host.h"
#include "common/base64.h"
#include "common/log.h"
#include "net/http_client.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstring>
#include <fstream>
#include <nlohmann/json.hpp>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <quickjs.h>
#include <sstream>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace hg {

namespace {
constexpr const char* kTag = "qjs";
using json = nlohmann::json;

struct HostBindingsState {
    const std::atomic<bool>* const* active_cancel_ptr = nullptr;
    std::string state_dir;
};

std::string js_to_string(JSContext* ctx, JSValueConst val) {
    size_t len = 0;
    const char* s = JS_ToCStringLen(ctx, &len, val);
    if (!s) return {};
    std::string out(s, len);
    JS_FreeCString(ctx, s);
    return out;
}

std::string js_exception_string(JSContext* ctx) {
    JSValue exc = JS_GetException(ctx);
    std::string msg = js_to_string(ctx, exc);
    JSValue stack = JS_GetPropertyStr(ctx, exc, "stack");
    if (!JS_IsUndefined(stack) && !JS_IsNull(stack)) {
        std::string st = js_to_string(ctx, stack);
        if (!st.empty()) msg += "\n" + st;
    }
    JS_FreeValue(ctx, stack);
    JS_FreeValue(ctx, exc);
    return msg;
}

std::string lower_str(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

const EVP_MD* resolve_md(const std::string& algo) {
    std::string a = lower_str(algo);
    if (a == "md5") return EVP_md5();
    if (a == "sha1") return EVP_sha1();
    if (a == "sha256") return EVP_sha256();
    if (a == "sha512") return EVP_sha512();
    return nullptr;
}

const EVP_CIPHER* resolve_cipher(const std::string& algo) {
    std::string a = lower_str(algo);
    if (a == "aes-128-cbc") return EVP_aes_128_cbc();
    if (a == "aes-128-ecb") return EVP_aes_128_ecb();
    if (a == "aes-128-ctr") return EVP_aes_128_ctr();
    if (a == "aes-256-cbc") return EVP_aes_256_cbc();
    if (a == "aes-256-ecb") return EVP_aes_256_ecb();
    if (a == "aes-256-ctr") return EVP_aes_256_ctr();
    return nullptr;
}

JSValue native_log(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    std::string lvl = argc > 0 ? js_to_string(ctx, argv[0]) : "info";
    std::string msg = argc > 1 ? js_to_string(ctx, argv[1]) : "";
    if (lvl == "error") HG_LOGE(kTag, "%s", msg.c_str());
    else if (lvl == "warn") HG_LOGW(kTag, "%s", msg.c_str());
    else HG_LOGD(kTag, "%s", msg.c_str());
    return JS_UNDEFINED;
}

JSValue native_random(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    int32_t n = 16;
    if (argc > 0) JS_ToInt32(ctx, &n, argv[0]);
    if (n < 0 || n > 65536) return JS_ThrowRangeError(ctx, "invalid random size");
    std::vector<uint8_t> buf(static_cast<size_t>(n));
    if (n > 0) RAND_bytes(buf.data(), n);
    std::string b64 = base64_encode(buf.data(), buf.size());
    return JS_NewStringLen(ctx, b64.data(), b64.size());
}

JSValue native_digest(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 2) return JS_ThrowTypeError(ctx, "digest requires algo, dataB64");
    std::string algo = js_to_string(ctx, argv[0]);
    std::string b64 = js_to_string(ctx, argv[1]);
    const EVP_MD* md = resolve_md(algo);
    if (!md) return JS_ThrowTypeError(ctx, "unsupported hash algorithm");

    std::vector<uint8_t> data = base64_decode(b64);
    uint8_t out[EVP_MAX_MD_SIZE];
    unsigned int out_len = 0;
    EVP_MD_CTX* mctx = EVP_MD_CTX_new();
    if (!mctx) return JS_ThrowInternalError(ctx, "EVP_MD_CTX_new failed");
    bool ok = EVP_DigestInit_ex(mctx, md, nullptr) == 1 &&
              EVP_DigestUpdate(mctx, data.data(), data.size()) == 1 &&
              EVP_DigestFinal_ex(mctx, out, &out_len) == 1;
    EVP_MD_CTX_free(mctx);
    if (!ok) return JS_ThrowInternalError(ctx, "EVP_Digest failed");
    std::string res = base64_encode(out, out_len);
    return JS_NewStringLen(ctx, res.data(), res.size());
}

JSValue native_crypt(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 6) return JS_ThrowTypeError(ctx, "crypt requires 6 args");
    bool is_decrypt = JS_ToBool(ctx, argv[0]) != 0;
    std::string algo = js_to_string(ctx, argv[1]);
    std::vector<uint8_t> key = base64_decode(js_to_string(ctx, argv[2]));
    std::vector<uint8_t> iv = base64_decode(js_to_string(ctx, argv[3]));
    bool padding = JS_ToBool(ctx, argv[4]) != 0;
    std::vector<uint8_t> data = base64_decode(js_to_string(ctx, argv[5]));

    const EVP_CIPHER* cipher = resolve_cipher(algo);
    if (!cipher) return JS_ThrowTypeError(ctx, "unsupported cipher algorithm");

    EVP_CIPHER_CTX* cctx = EVP_CIPHER_CTX_new();
    if (!cctx) return JS_ThrowInternalError(ctx, "EVP_CIPHER_CTX_new failed");

    std::vector<uint8_t> out(data.size() + 32);
    int out1 = 0, out2 = 0;
    bool ok = EVP_CipherInit_ex(cctx, cipher, nullptr, key.data(),
                                iv.empty() ? nullptr : iv.data(), is_decrypt ? 0 : 1) == 1 &&
              EVP_CIPHER_CTX_set_padding(cctx, padding ? 1 : 0) == 1 &&
              EVP_CipherUpdate(cctx, out.data(), &out1, data.data(), static_cast<int>(data.size())) == 1 &&
              EVP_CipherFinal_ex(cctx, out.data() + out1, &out2) == 1;
    EVP_CIPHER_CTX_free(cctx);
    if (!ok) return JS_ThrowInternalError(ctx, "EVP_Cipher failed");
    out.resize(static_cast<size_t>(out1 + out2));
    std::string res = base64_encode(out.data(), out.size());
    return JS_NewStringLen(ctx, res.data(), res.size());
}

JSValue native_gzip(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1) return JS_ThrowTypeError(ctx, "gzip requires dataB64");
    std::vector<uint8_t> in = base64_decode(js_to_string(ctx, argv[0]));
    std::vector<uint8_t> out;
    if (!gzip_compress(in.data(), in.size(), out)) {
        return JS_ThrowInternalError(ctx, "gzip_compress failed");
    }
    std::string res = base64_encode(out.data(), out.size());
    return JS_NewStringLen(ctx, res.data(), res.size());
}

JSValue native_gunzip(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1) return JS_ThrowTypeError(ctx, "gunzip requires dataB64");
    std::vector<uint8_t> in = base64_decode(js_to_string(ctx, argv[0]));
    int32_t limit = 4 * 1024 * 1024;
    if (argc > 1) JS_ToInt32(ctx, &limit, argv[1]);
    std::vector<uint8_t> out;
    if (!gzip_decompress(in.data(), in.size(), out, static_cast<size_t>(std::max(1024, limit)))) {
        return JS_ThrowInternalError(ctx, "gzip_decompress failed");
    }
    std::string res = base64_encode(out.data(), out.size());
    return JS_NewStringLen(ctx, res.data(), res.size());
}

JSValue native_http_request(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1) return JS_ThrowTypeError(ctx, "httpRequest requires json string");
    std::string req_str = js_to_string(ctx, argv[0]);
    json jreq;
    try {
        jreq = json::parse(req_str);
    } catch (const std::exception& e) {
        json err = {{"error", e.what()}, {"code", "ERR_BAD_REQUEST"}};
        std::string s = err.dump();
        return JS_NewStringLen(ctx, s.data(), s.size());
    }

    auto* state = static_cast<HostBindingsState*>(JS_GetContextOpaque(ctx));
    HttpRequest hreq;
    hreq.url = jreq.value("url", "");
    hreq.method = jreq.value("method", "GET");
    hreq.timeout_ms = jreq.value("timeoutMs", 15000);
    hreq.max_redirects = 0; // handled by axios.cjs
    hreq.max_bytes = 12 * 1024 * 1024;
    if (state && state->active_cancel_ptr) hreq.cancel = *state->active_cancel_ptr;

    if (jreq.contains("headers") && jreq["headers"].is_object()) {
        for (auto& [k, v] : jreq["headers"].items()) {
            if (v.is_string()) hreq.headers[k] = v.get<std::string>();
        }
    }
    if (jreq.contains("bodyB64") && jreq["bodyB64"].is_string()) {
        hreq.body = base64_decode(jreq["bodyB64"].get<std::string>());
    }
    bool binary = jreq.value("binary", false);

    HttpResponse hresp = http_perform(hreq);
    json jresp;
    if (!hresp.ok) {
        jresp["error"] = hresp.error.empty() ? "network error" : hresp.error;
        jresp["code"] = hresp.error_code.empty() ? "ERR_NETWORK" : hresp.error_code;
    } else {
        jresp["status"] = hresp.status;
        jresp["statusText"] = hresp.status_text;
        json hdrs = json::object();
        for (const auto& [k, v] : hresp.headers) hdrs[k] = v;
        jresp["headers"] = std::move(hdrs);
        if (binary) {
            jresp["bodyB64"] = base64_encode(hresp.body.data(), hresp.body.size());
        } else {
            jresp["bodyText"] = std::string(reinterpret_cast<const char*>(hresp.body.data()), hresp.body.size());
        }
    }
    std::string out = jresp.dump(-1, ' ', false, json::error_handler_t::replace);
    return JS_NewStringLen(ctx, out.data(), out.size());
}

std::string account_file_path(const HostBindingsState* state) {
    if (!state || state->state_dir.empty()) return {};
    return state->state_dir + "/account_session.json";
}

JSValue native_account_load(JSContext* ctx, JSValueConst, int, JSValueConst*) {
    auto* state = static_cast<HostBindingsState*>(JS_GetContextOpaque(ctx));
    const std::string file = account_file_path(state);
    if (file.empty()) return JS_NewStringLen(ctx, "", 0);
    std::ifstream ifs(file, std::ios::binary);
    if (!ifs) return JS_NewStringLen(ctx, "", 0);
    std::string data((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    if (data.size() > 64 * 1024) data.clear();
    return JS_NewStringLen(ctx, data.data(), data.size());
}

JSValue native_account_save(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* state = static_cast<HostBindingsState*>(JS_GetContextOpaque(ctx));
    const std::string file = account_file_path(state);
    if (file.empty() || argc < 1) return JS_FALSE;
    std::string data = js_to_string(ctx, argv[0]);
    if (data.empty() || data.size() > 64 * 1024) return JS_FALSE;
    ::mkdir(state->state_dir.c_str(), 0700);
    const std::string tmp = file + ".tmp";
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs) return JS_FALSE;
        ofs.write(data.data(), static_cast<std::streamsize>(data.size()));
        ofs.flush();
        if (!ofs.good()) return JS_FALSE;
    }
    ::chmod(tmp.c_str(), 0600);
    if (::rename(tmp.c_str(), file.c_str()) != 0) {
        ::unlink(tmp.c_str());
        return JS_FALSE;
    }
    return JS_TRUE;
}

JSValue native_account_clear(JSContext* ctx, JSValueConst, int, JSValueConst*) {
    auto* state = static_cast<HostBindingsState*>(JS_GetContextOpaque(ctx));
    const std::string file = account_file_path(state);
    if (!file.empty()) ::unlink(file.c_str());
    return JS_TRUE;
}

} // namespace

ProtocolHost::ProtocolHost() = default;

ProtocolHost::~ProtocolHost() {
    shutdown();
}

void ProtocolHost::shutdown() {
    std::lock_guard<std::mutex> lk(mu_);
    if (ctx_) {
        auto* state = static_cast<HostBindingsState*>(JS_GetContextOpaque(ctx_));
        delete state;
        JS_SetContextOpaque(ctx_, nullptr);
        JS_FreeContext(ctx_);
        ctx_ = nullptr;
    }
    if (rt_) {
        JS_FreeRuntime(rt_);
        rt_ = nullptr;
    }
}

void ProtocolHost::set_state_dir(std::string state_dir) {
    std::lock_guard<std::mutex> lk(mu_);
    state_dir_ = std::move(state_dir);
}

bool ProtocolHost::init_from_file(const std::string& js_path, std::string& err) {
    std::ifstream ifs(js_path, std::ios::binary);
    if (!ifs) {
        err = "Cannot open protocol bundle: " + js_path;
        return false;
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return init_from_source(oss.str(), js_path, err);
}

bool ProtocolHost::init_from_source(const std::string& js_code, const std::string& filename, std::string& err) {
    shutdown();
    std::lock_guard<std::mutex> lk(mu_);

    rt_ = JS_NewRuntime();
    if (!rt_) {
        err = "JS_NewRuntime failed";
        return false;
    }
    // Cap QuickJS heap to 32 MB to keep MCU2 memory footprint tight
    JS_SetMemoryLimit(rt_, 32 * 1024 * 1024);
    JS_SetMaxStackSize(rt_, 2 * 1024 * 1024);

    ctx_ = JS_NewContext(rt_);
    if (!ctx_) {
        JS_FreeRuntime(rt_);
        rt_ = nullptr;
        err = "JS_NewContext failed";
        return false;
    }

    auto* state = new HostBindingsState{&active_cancel_, state_dir_};
    JS_SetContextOpaque(ctx_, state);

    JSValue global = JS_GetGlobalObject(ctx_);
    JSValue native = JS_NewObject(ctx_);
    JS_SetPropertyStr(ctx_, native, "log", JS_NewCFunction(ctx_, native_log, "log", 2));
    JS_SetPropertyStr(ctx_, native, "random", JS_NewCFunction(ctx_, native_random, "random", 1));
    JS_SetPropertyStr(ctx_, native, "digest", JS_NewCFunction(ctx_, native_digest, "digest", 2));
    JS_SetPropertyStr(ctx_, native, "crypt", JS_NewCFunction(ctx_, native_crypt, "crypt", 6));
    JS_SetPropertyStr(ctx_, native, "gzip", JS_NewCFunction(ctx_, native_gzip, "gzip", 1));
    JS_SetPropertyStr(ctx_, native, "gunzip", JS_NewCFunction(ctx_, native_gunzip, "gunzip", 2));
    JS_SetPropertyStr(ctx_, native, "httpRequest", JS_NewCFunction(ctx_, native_http_request, "httpRequest", 1));
    JS_SetPropertyStr(ctx_, native, "accountLoad", JS_NewCFunction(ctx_, native_account_load, "accountLoad", 0));
    JS_SetPropertyStr(ctx_, native, "accountSave", JS_NewCFunction(ctx_, native_account_save, "accountSave", 1));
    JS_SetPropertyStr(ctx_, native, "accountClear", JS_NewCFunction(ctx_, native_account_clear, "accountClear", 0));
    JS_SetPropertyStr(ctx_, global, "Native", native);
    JS_FreeValue(ctx_, global);

    JSValue val = JS_Eval(ctx_, js_code.data(), js_code.size(), filename.c_str(), JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(val)) {
        err = "protocol.js eval error: " + js_exception_string(ctx_);
        JS_FreeValue(ctx_, val);
        return false;
    }
    JS_FreeValue(ctx_, val);

    // Drain any init jobs
    JSContext* jctx = nullptr;
    while (JS_ExecutePendingJob(rt_, &jctx) > 0) {}

    HG_LOGI(kTag, "QuickJS protocol initialized (%zu KB)", js_code.size() / 1024);
    return true;
}

bool ProtocolHost::invoke_json(const std::string& method, const std::string& args_json,
                               std::string& out_json, std::string& err,
                               const std::atomic<bool>* cancel) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!ctx_ || !rt_) {
        err = "ProtocolHost not initialized";
        return false;
    }
    // Update QuickJS stack top for the calling worker thread (prevents false stack overflow)
    JS_UpdateStackTop(rt_);
    active_cancel_ = cancel;
    struct Guard {
        const std::atomic<bool>*& ref;
        ~Guard() { ref = nullptr; }
    } guard{active_cancel_};

    JSValue global = JS_GetGlobalObject(ctx_);
    JSValue invoke = JS_GetPropertyStr(ctx_, global, "__hg_invoke");
    JSValue poll_timers = JS_GetPropertyStr(ctx_, global, "__hg_pollTimers");

    JSValue argv[2] = {
        JS_NewStringLen(ctx_, method.data(), method.size()),
        JS_NewStringLen(ctx_, args_json.data(), args_json.size()),
    };
    JSValue call_res = JS_Call(ctx_, invoke, global, 2, argv);
    JS_FreeValue(ctx_, argv[0]);
    JS_FreeValue(ctx_, argv[1]);
    if (JS_IsException(call_res)) {
        err = js_exception_string(ctx_);
        JS_FreeValue(ctx_, call_res);
        JS_FreeValue(ctx_, poll_timers);
        JS_FreeValue(ctx_, invoke);
        JS_FreeValue(ctx_, global);
        return false;
    }
    JS_FreeValue(ctx_, call_res);

    using Clock = std::chrono::steady_clock;
    auto deadline = Clock::now() + std::chrono::seconds(30);
    auto cancel_deadline = Clock::time_point::max();
    bool cancel_observed = false;
    bool done = false;
    while (!done) {
        JSContext* jctx = nullptr;
        int jrc = 0;
        while ((jrc = JS_ExecutePendingJob(rt_, &jctx)) > 0) {}
        if (jrc < 0) {
            err = js_exception_string(jctx ? jctx : ctx_);
            break;
        }

        JSValue vdone = JS_GetPropertyStr(ctx_, global, "__hg_done");
        done = JS_ToBool(ctx_, vdone) != 0;
        JS_FreeValue(ctx_, vdone);
        if (done) break;

        if (cancel && cancel->load(std::memory_order_acquire)) {
            // Do not abandon a live JS promise chain: shared callbacks would keep running
            // during the next invoke and corrupt playbackQueue / __hg_result. Native HTTP
            // observes the same cancel flag and rejects within ~200 ms; give queued timers
            // (at most the 1 s playback pacing timer) time to unwind cleanly.
            if (!cancel_observed) {
                cancel_observed = true;
                cancel_deadline = Clock::now() + std::chrono::milliseconds(3500);
                HG_LOGD(kTag, "Protocol call canceled; waiting for JS promise to settle");
            }
            if (Clock::now() >= cancel_deadline) {
                err = "canceled";
                break;
            }
        }
        if (Clock::now() > deadline) {
            err = "protocol call timed out";
            break;
        }

        int32_t next_ms = -1;
        if (JS_IsFunction(ctx_, poll_timers)) {
            JSValue vms = JS_Call(ctx_, poll_timers, global, 0, nullptr);
            if (!JS_IsException(vms)) {
                JS_ToInt32(ctx_, &next_ms, vms);
            }
            JS_FreeValue(ctx_, vms);
        }
        if (next_ms < 0) {
            // __hg_pollTimers may just have fired the last timer and queued
            // microtasks that resolve the awaited Promise (and possibly schedule
            // another timer). Drain those jobs before declaring the protocol dead.
            int quiet_rounds = 0;
            while (!done && next_ms < 0 && quiet_rounds < 16) {
                ++quiet_rounds;
                int jrc2 = 0;
                while ((jrc2 = JS_ExecutePendingJob(rt_, &jctx)) > 0) {}
                if (jrc2 < 0) {
                    err = js_exception_string(jctx ? jctx : ctx_);
                    break;
                }
                JSValue vdone2 = JS_GetPropertyStr(ctx_, global, "__hg_done");
                done = JS_ToBool(ctx_, vdone2) != 0;
                JS_FreeValue(ctx_, vdone2);
                if (done || !err.empty()) break;
                if (JS_IsFunction(ctx_, poll_timers)) {
                    JSValue vms2 = JS_Call(ctx_, poll_timers, global, 0, nullptr);
                    if (!JS_IsException(vms2)) JS_ToInt32(ctx_, &next_ms, vms2);
                    JS_FreeValue(ctx_, vms2);
                }
            }
            if (done || !err.empty()) {
                if (err.empty()) break;
                break;
            }
            if (next_ms < 0) {
                if (cancel_observed) {
                    err = "canceled";
                } else {
                    HG_LOGE(kTag, "Protocol promise unsettled (method=%s)", method.c_str());
                    JSValue dbg_fn = JS_GetPropertyStr(ctx_, global, "__hg_debugState");
                    if (JS_IsFunction(ctx_, dbg_fn)) {
                        JSValue dbg = JS_Call(ctx_, dbg_fn, global, 0, nullptr);
                        if (!JS_IsException(dbg)) {
                            std::string d = js_to_string(ctx_, dbg);
                            HG_LOGE(kTag, "Protocol pending state: %s", d.c_str());
                        } else {
                            JSValue exc = JS_GetException(ctx_);
                            JS_FreeValue(ctx_, exc);
                        }
                        JS_FreeValue(ctx_, dbg);
                    }
                    JS_FreeValue(ctx_, dbg_fn);
                    err = "protocol promise unsettled";
                }
                break;
            }
        }
        int sleep_ms = std::min<int>(std::max<int>(1, next_ms), 50);
        std::this_thread::sleep_for(std::chrono::milliseconds(sleep_ms));
    }

    bool ok = false;
    if (done) {
        JSValue verr = JS_GetPropertyStr(ctx_, global, "__hg_error");
        JSValue vres = JS_GetPropertyStr(ctx_, global, "__hg_result");
        if (!JS_IsNull(verr) && !JS_IsUndefined(verr)) {
            err = js_to_string(ctx_, verr);
        } else if (JS_IsString(vres)) {
            out_json = js_to_string(ctx_, vres);
            ok = true;
        } else {
            err = "empty protocol result";
        }
        JS_FreeValue(ctx_, verr);
        JS_FreeValue(ctx_, vres);
    }

    JS_FreeValue(ctx_, poll_timers);
    JS_FreeValue(ctx_, invoke);
    JS_FreeValue(ctx_, global);
    JS_RunGC(rt_);
    return ok;
}

BrowseResult ProtocolHost::browse(const std::string& category, const std::string& genre, int page,
                                  const std::atomic<bool>* cancel) {
    BrowseResult r;
    json args = {{"category", category}, {"genre", genre}, {"page", page}};
    std::string out, err;
    if (!invoke_json("browse", args.dump(), out, err, cancel)) {
        r.error = err;
        return r;
    }
    try {
        auto j = json::parse(out);
        r.success = j.value("success", false);
        r.error = j.value("error", "");
        r.channel = j.value("channel", "");
        r.page = j.value("page", page);
        r.has_more = j.value("hasMore", false);
        if (j.contains("results") && j["results"].is_array()) {
            for (const auto& it : j["results"]) {
                DramaItem d;
                d.series_id = it.value("series_id", "");
                d.title = it.value("series_title", "");
                d.cover = it.value("cover", "");
                d.episode_count = it.value("episode_count", 0);
                d.episode_label = it.value("episode_label", "");
                if (it.contains("tags") && it["tags"].is_array()) {
                    for (const auto& t : it["tags"]) {
                        if (t.is_string()) d.tags.push_back(t.get<std::string>());
                    }
                }
                if (!d.series_id.empty()) r.results.push_back(std::move(d));
            }
        }
        if (j.contains("genres") && j["genres"].is_array()) {
            for (const auto& g : j["genres"]) {
                GenreItem gi;
                gi.slug = g.value("slug", "");
                gi.label = g.value("label", "");
                if (!gi.slug.empty()) r.genres.push_back(std::move(gi));
            }
        }
    } catch (const std::exception& e) {
        r.success = false;
        r.error = e.what();
    }
    return r;
}

BrowseResult ProtocolHost::search(const std::string& keyword, int page, const std::atomic<bool>* cancel) {
    BrowseResult r;
    json args = {{"keyword", keyword}, {"page", page}};
    std::string out, err;
    if (!invoke_json("search", args.dump(), out, err, cancel)) {
        r.error = err;
        return r;
    }
    try {
        auto j = json::parse(out);
        r.success = j.value("success", false);
        r.error = j.value("error", "");
        r.page = j.value("page", page);
        r.has_more = j.value("hasMore", false);
        if (j.contains("results") && j["results"].is_array()) {
            for (const auto& it : j["results"]) {
                DramaItem d;
                d.series_id = it.value("series_id", "");
                d.title = it.value("series_title", "");
                d.cover = it.value("cover", "");
                d.episode_count = it.value("episode_count", 0);
                d.episode_label = it.value("episode_label", "");
                if (it.contains("tags") && it["tags"].is_array()) {
                    for (const auto& t : it["tags"]) {
                        if (t.is_string()) d.tags.push_back(t.get<std::string>());
                    }
                }
                if (!d.series_id.empty()) r.results.push_back(std::move(d));
            }
        }
    } catch (const std::exception& e) {
        r.success = false;
        r.error = e.what();
    }
    return r;
}

DramaDetail ProtocolHost::detail(const std::string& series_id, const std::atomic<bool>* cancel) {
    DramaDetail r;
    json args = {{"seriesId", series_id}};
    std::string out, err;
    if (!invoke_json("detail", args.dump(), out, err, cancel)) {
        r.error = err;
        return r;
    }
    try {
        auto j = json::parse(out);
        r.success = j.value("success", false);
        r.error = j.value("error", "");
        if (r.success && j.contains("detail") && j["detail"].is_object()) {
            const auto& d = j["detail"];
            r.series_id = d.value("series_id", series_id);
            r.title = d.value("series_title", "");
            r.cover = d.value("cover", "");
            r.description = d.value("description", "");
            r.total = d.value("total", 0);
            if (d.contains("episodes") && d["episodes"].is_array()) {
                for (const auto& ep : d["episodes"]) {
                    EpisodeItem item;
                    item.vid = ep.value("vid", "");
                    item.index = ep.value("index", 0);
                    item.title = ep.value("title", "");
                    if (!item.vid.empty()) r.episodes.push_back(std::move(item));
                }
            }
        }
    } catch (const std::exception& e) {
        r.success = false;
        r.error = e.what();
    }
    return r;
}

PlayUrlResult ProtocolHost::play_url(const std::string& series_id, const std::string& vid,
                                     const std::string& quality, const std::string& prefer_codec,
                                     const std::atomic<bool>* cancel) {
    PlayUrlResult r;
    json args = {
        {"seriesId", series_id},
        {"vid", vid},
        {"quality", quality},
        {"preferCodec", prefer_codec},
    };
    std::string out, err;
    if (!invoke_json("playUrl", args.dump(), out, err, cancel)) {
        r.error = err;
        return r;
    }
    try {
        auto j = json::parse(out);
        r.success = j.value("success", false);
        r.error = j.value("error", "");
        if (j.contains("variants") && j["variants"].is_array()) {
            for (const auto& v : j["variants"]) {
                PlayVariant pv;
                pv.url = v.value("url", "");
                pv.content_key = v.value("contentKey", "");
                pv.codec = v.value("codec", "h264");
                pv.quality = v.value("quality", quality);
                pv.referer = v.value("referer", "");
                pv.user_agent = v.value("userAgent", "");
                pv.source = v.value("source", "app");
                if (!pv.url.empty()) r.variants.push_back(std::move(pv));
            }
        }
    } catch (const std::exception& e) {
        r.success = false;
        r.error = e.what();
    }
    return r;
}

namespace {

AccountProfile parse_account_profile(const json& j) {
    AccountProfile p;
    p.signed_in = j.value("signedIn", false);
    p.error = j.value("error", "");
    if (j.contains("account") && j["account"].is_object()) {
        const auto& a = j["account"];
        p.id = a.value("id", "");
        p.nickname = a.value("nickname", "");
        p.avatar = a.value("avatar", "");
        if (p.signed_in && p.id.empty()) p.signed_in = false;
    }
    return p;
}

} // namespace

AccountProfile ProtocolHost::account_status(bool verify) {
    AccountProfile p;
    json args = {{"verify", verify}};
    std::string out, err;
    if (!invoke_json("accountStatus", args.dump(), out, err, nullptr)) {
        p.error = err;
        return p;
    }
    try {
        p = parse_account_profile(json::parse(out));
    } catch (const std::exception& e) {
        p.error = e.what();
    }
    return p;
}

AccountQrResult ProtocolHost::account_start_qr() {
    AccountQrResult r;
    std::string out, err;
    if (!invoke_json("accountStartQr", "{}", out, err, nullptr)) {
        r.error = err;
        return r;
    }
    try {
        auto j = json::parse(out);
        r.success = j.value("success", false);
        r.error = j.value("error", "");
        r.login_id = j.value("loginId", "");
        r.image = j.value("image", "");
        r.expires_in = j.value("expiresIn", 0);
    } catch (const std::exception& e) {
        r.error = e.what();
    }
    return r;
}

AccountQrResult ProtocolHost::account_poll_qr(const std::string& login_id) {
    AccountQrResult r;
    json args = {{"loginId", login_id}};
    std::string out, err;
    if (!invoke_json("accountPollQr", args.dump(), out, err, nullptr)) {
        r.error = err;
        return r;
    }
    try {
        auto j = json::parse(out);
        r.success = j.value("success", false);
        r.signed_in = j.value("signedIn", false);
        r.status = j.value("status", "");
        r.error = j.value("error", "");
        r.account = parse_account_profile(j);
        if (r.signed_in) r.status = "signed-in";
    } catch (const std::exception& e) {
        r.error = e.what();
    }
    return r;
}

AccountProfile ProtocolHost::account_logout() {
    AccountProfile p;
    std::string out, err;
    if (!invoke_json("accountLogout", "{}", out, err, nullptr)) {
        p.error = err;
        return p;
    }
    try {
        p = parse_account_profile(json::parse(out));
    } catch (const std::exception& e) {
        p.error = e.what();
    }
    return p;
}

BrowseResult ProtocolHost::account_favorites() {
    BrowseResult r;
    std::string out, err;
    if (!invoke_json("accountFavorites", "{}", out, err, nullptr)) {
        r.error = err;
        return r;
    }
    try {
        auto j = json::parse(out);
        r.success = j.value("success", false);
        r.error = j.value("error", "");
        if (j.contains("results") && j["results"].is_array()) {
            for (const auto& it : j["results"]) {
                DramaItem d;
                d.series_id = it.value("series_id", "");
                d.title = it.value("title", it.value("series_title", ""));
                d.cover = it.value("cover", "");
                d.episode_count = it.value("episode_count", 0);
                if (!d.series_id.empty()) r.results.push_back(std::move(d));
            }
        }
    } catch (const std::exception& e) {
        r.success = false;
        r.error = e.what();
    }
    return r;
}

CloudHistoryResult ProtocolHost::account_history() {
    CloudHistoryResult r;
    std::string out, err;
    if (!invoke_json("accountHistory", "{}", out, err, nullptr)) {
        r.error = err;
        return r;
    }
    try {
        auto j = json::parse(out);
        r.success = j.value("success", false);
        r.signed_in = j.value("signedIn", false);
        r.error = j.value("error", "");
        if (j.contains("results") && j["results"].is_array()) {
            for (const auto& it : j["results"]) {
                CloudHistoryItem h;
                h.series_id = it.value("series_id", "");
                h.title = it.value("title", it.value("series_title", ""));
                h.cover = it.value("cover", "");
                h.episode_id = it.value("episode_id", "");
                h.episode_index = it.value("episode_index", 1);
                h.total_episodes = it.value("total_episodes", 0);
                h.position_sec = it.value("position_sec", 0.0);
                h.duration_sec = it.value("duration_sec", 0.0);
                if (!h.series_id.empty()) r.items.push_back(std::move(h));
            }
        }
    } catch (const std::exception& e) {
        r.success = false;
        r.error = e.what();
    }
    return r;
}

void ProtocolHost::reset_device() {
    std::string out, err;
    invoke_json("resetDevice", "{}", out, err, nullptr);
}

} // namespace hg
