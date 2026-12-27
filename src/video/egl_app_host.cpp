#include "video/egl_app_host.h"
#include "common/log.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>

extern "C" {
#include <libavutil/frame.h>
#include <va/va.h>
#include <va/va_drmcommon.h>
}

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/prctl.h>
#include <sys/un.h>
#include <unistd.h>

namespace hg {

namespace {
constexpr const char* kTag = "egl";
constexpr const char* kWinName = "WebApp.tesla.hongguo";
constexpr int kBottomBarY = 1100;

uint64_t now_ms() {
    using namespace std::chrono;
    return static_cast<uint64_t>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

bool rects_overlap(const ScreenRect& a, const ScreenRect& b) {
    if (a.w <= 0 || a.h <= 0 || b.w <= 0 || b.h <= 0) return false;
    return (a.x < b.x + b.w) && (a.x + a.w > b.x) &&
           (a.y < b.y + b.h) && (a.y + a.h > b.y);
}

bool parse_i2v_geom(const std::string& path, ScreenRect& area, std::vector<ScreenRect>& occs) {
    FILE* fp = std::fopen(path.c_str(), "r");
    if (!fp) return false;
    char line[1024];
    bool found = false;
    while (std::fgets(line, sizeof(line), fp)) {
        long len = 0, crc = 0, seq = 0;
        char name[64] = {};
        int regions = 0, n = 0;
        if (std::sscanf(line, "%ld %ld %ld %63s %d%n", &len, &crc, &seq, name, &regions, &n) == 5 &&
            std::strcmp(name, "cid") == 0 && regions >= 1) {
            const char* p = line + n;
            int x = 0, y = 0, w = 0, h = 0, pl = 0, pt = 0, pr = 0, pb = 0, n2 = 0;
            if (std::sscanf(p, "%d %d %d %d %d %d %d %d%n",
                            &x, &y, &w, &h, &pl, &pt, &pr, &pb, &n2) == 8) {
                if (y >= kBottomBarY) h = 0;
                else if (y + h > kBottomBarY) h = kBottomBarY - y;
                area = ScreenRect{x, y, w, h};
                occs.clear();
                p += n2;
                for (int i = 1; i < regions; ++i) {
                    int ox = 0, oy = 0, ow = 0, oh = 0, n3 = 0;
                    if (std::sscanf(p, "%d %d %d %d%n", &ox, &oy, &ow, &oh, &n3) == 4) {
                        ScreenRect o{ox, oy, ow, oh};
                        if (oy < kBottomBarY && rects_overlap(area, o)) occs.push_back(o);
                        p += n3;
                    } else break;
                }
                found = true;
            }
        }
    }
    std::fclose(fp);
    return found;
}

int create_unix_server(const std::string& path) {
    if (path.empty() || path.size() >= sizeof(sockaddr_un::sun_path)) return -1;
    ::unlink(path.c_str());
    int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(fd, 8) != 0) {
        ::close(fd);
        ::unlink(path.c_str());
        return -1;
    }
    ::chmod(path.c_str(), 0666);
    return fd;
}

GLuint compile_shader(GLenum type, const char* src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512] = {};
        glGetShaderInfoLog(s, sizeof(log), nullptr, log);
        HG_LOGE(kTag, "Shader compile error: %s", log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

GLuint link_program(const char* vs, const char* fs) {
    GLuint v = compile_shader(GL_VERTEX_SHADER, vs);
    GLuint f = compile_shader(GL_FRAGMENT_SHADER, fs);
    if (!v || !f) { if (v) glDeleteShader(v); if (f) glDeleteShader(f); return 0; }
    GLuint p = glCreateProgram();
    glAttachShader(p, v);
    glAttachShader(p, f);
    glBindAttribLocation(p, 0, "a_pos");
    glLinkProgram(p);
    glDeleteShader(v);
    glDeleteShader(f);
    return p;
}

// NV12 zero-copy VAAPI DMA-BUF + SW fallback video quad renderer
struct VideoGl {
    GLuint prog = 0;
    GLint u_y = -1, u_uv = -1, u_rg = -1, u_scale = -1;
    GLuint tex[2] = {0, 0};
    PFNEGLCREATEIMAGEKHRPROC egl_create_img = nullptr;
    PFNEGLDESTROYIMAGEKHRPROC egl_destroy_img = nullptr;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC gl_img_target_tex2d = nullptr;
    bool can_dmabuf = false;
    bool dmabuf_logged = false;
    int active_uv_rg = 0;
    int tex_w = 0, tex_h = 0;
    uint64_t uploaded_gen = 0;

    void init() {
        const char* vs =
            "attribute vec2 a_pos;\n"
            "uniform vec2 u_scale;\n"
            "varying vec2 v_uv;\n"
            "void main() {\n"
            "  v_uv = vec2(a_pos.x * 0.5 + 0.5, 0.5 - a_pos.y * 0.5);\n"
            "  gl_Position = vec4(a_pos * u_scale, 0.0, 1.0);\n"
            "}\n";
        const char* fs =
            "precision mediump float;\n"
            "uniform sampler2D u_tex_y;\n"
            "uniform sampler2D u_tex_uv;\n"
            "uniform int u_uv_rg;\n"
            "varying vec2 v_uv;\n"
            "void main() {\n"
            "  float y = (texture2D(u_tex_y, v_uv).r * 255.0 - 16.0) / 219.0;\n"
            "  vec4 uvs = texture2D(u_tex_uv, v_uv);\n"
            "  float u = (uvs.r * 255.0 - 128.0) / 224.0;\n"
            "  float v = ((u_uv_rg == 1 ? uvs.g : uvs.a) * 255.0 - 128.0) / 224.0;\n"
            "  vec3 rgb = vec3(y + 1.5748 * v, y - 0.187324 * u - 0.468124 * v, y + 1.8556 * u);\n"
            "  gl_FragColor = vec4(clamp(rgb, 0.0, 1.0), 1.0);\n"
            "}\n";
        prog = link_program(vs, fs);
        u_y = glGetUniformLocation(prog, "u_tex_y");
        u_uv = glGetUniformLocation(prog, "u_tex_uv");
        u_rg = glGetUniformLocation(prog, "u_uv_rg");
        u_scale = glGetUniformLocation(prog, "u_scale");

        egl_create_img = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(eglGetProcAddress("eglCreateImageKHR"));
        egl_destroy_img = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(eglGetProcAddress("eglDestroyImageKHR"));
        gl_img_target_tex2d = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(eglGetProcAddress("glEGLImageTargetTexture2DOES"));
        can_dmabuf = (egl_create_img && egl_destroy_img && gl_img_target_tex2d);

        glGenTextures(2, tex);
        for (int i = 0; i < 2; ++i) {
            glBindTexture(GL_TEXTURE_2D, tex[i]);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        }
    }

    void destroy() {
        glDeleteTextures(2, tex);
        tex[0] = tex[1] = 0;
        if (prog) glDeleteProgram(prog);
        prog = 0;
    }

    void draw_in_viewport(EGLDisplay edpy, int win_h, const VideoViewport& vp,
                          const std::shared_ptr<DecodedVideoFrame>& frame, uint64_t fgen) {
        if (!vp.active || vp.w <= 0 || vp.h <= 0 || !frame || frame->width <= 0 || frame->height <= 0) return;

        if (fgen != uploaded_gen) {
            uploaded_gen = fgen;
            tex_w = frame->width;
            tex_h = frame->height;
            bool imported = false;

            if (frame->is_vaapi && frame->va_frame && frame->va_display && can_dmabuf) {
                VADisplay va = frame->va_display;
                VASurfaceID surf = static_cast<VASurfaceID>(reinterpret_cast<uintptr_t>(frame->va_frame->data[3]));
                VADRMPRIMESurfaceDescriptor desc{};
                if (vaExportSurfaceHandle(va, surf, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                          VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_SEPARATE_LAYERS,
                                          &desc) == VA_STATUS_SUCCESS) {
                    if (desc.num_layers == 2 && desc.layers[0].num_planes == 1 && desc.layers[1].num_planes == 1) {
                        bool ok = true;
                        for (int i = 0; i < 2; ++i) {
                            unsigned obj = desc.layers[i].object_index[0];
                            uint64_t mod = desc.objects[obj].drm_format_modifier;
                            EGLint a[] = {
                                EGL_WIDTH, (frame->width + i) >> i,
                                EGL_HEIGHT, (frame->height + i) >> i,
                                EGL_LINUX_DRM_FOURCC_EXT, static_cast<EGLint>(desc.layers[i].drm_format),
                                EGL_DMA_BUF_PLANE0_FD_EXT, desc.objects[obj].fd,
                                EGL_DMA_BUF_PLANE0_PITCH_EXT, static_cast<EGLint>(desc.layers[i].pitch[0]),
                                EGL_DMA_BUF_PLANE0_OFFSET_EXT, static_cast<EGLint>(desc.layers[i].offset[0]),
                                EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, static_cast<EGLint>(mod & 0xffffffffULL),
                                EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, static_cast<EGLint>(mod >> 32),
                                EGL_NONE
                            };
                            EGLImageKHR img = egl_create_img(edpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, a);
                            if (img != EGL_NO_IMAGE_KHR) {
                                glActiveTexture(GL_TEXTURE0 + i);
                                glBindTexture(GL_TEXTURE_2D, tex[i]);
                                gl_img_target_tex2d(GL_TEXTURE_2D, img);
                                egl_destroy_img(edpy, img);
                            } else ok = false;
                        }
                        if (ok) {
                            imported = true;
                            active_uv_rg = 1;
                            if (!dmabuf_logged) {
                                dmabuf_logged = true;
                                HG_LOGI(kTag, "Zero-copy VAAPI DMA-BUF EGL import active (%dx%d)", tex_w, tex_h);
                            }
                        }
                    }
                    for (unsigned i = 0; i < desc.num_objects; ++i) ::close(desc.objects[i].fd);
                }
            }

            if (!imported && !frame->y_plane.empty()) {
                glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
                glActiveTexture(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_2D, tex[0]);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, tex_w, tex_h, 0,
                             GL_LUMINANCE, GL_UNSIGNED_BYTE, frame->y_plane.data());
                glActiveTexture(GL_TEXTURE1);
                glBindTexture(GL_TEXTURE_2D, tex[1]);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE_ALPHA, tex_w / 2, tex_h / 2, 0,
                             GL_LUMINANCE_ALPHA, GL_UNSIGNED_BYTE, frame->uv_plane.data());
                active_uv_rg = 0;
            }
        }

        // Aspect-fit video inside vp (OpenGL origin is bottom-left)
        int gl_y = std::max(0, win_h - vp.y - vp.h);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_BLEND);
        glViewport(vp.x, gl_y, vp.w, vp.h);

        float fa = static_cast<float>(tex_w) / static_cast<float>(tex_h);
        float va = static_cast<float>(vp.w) / static_cast<float>(vp.h);
        float qx = 1.0f, qy = 1.0f;
        if (fa > va) qy = va / fa;
        else qx = fa / va;
        static constexpr GLfloat kUnitQuad[8] = {
            -1.0f, -1.0f,
             1.0f, -1.0f,
            -1.0f,  1.0f,
             1.0f,  1.0f
        };

        glUseProgram(prog);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, tex[0]);
        glUniform1i(u_y, 0);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, tex[1]);
        glUniform1i(u_uv, 1);
        glUniform1i(u_rg, active_uv_rg);
        glUniform2f(u_scale, qx, qy);

        glBindBuffer(GL_ARRAY_BUFFER, 0);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, kUnitQuad);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glDisableVertexAttribArray(0);
    }
};

} // namespace

EglAppHost::EglAppHost(std::string geom_path, std::string shell_sock_path,
                       std::string font_path, AppUi& ui)
    : geom_path_(std::move(geom_path)),
      shell_sock_path_(std::move(shell_sock_path)),
      font_path_(std::move(font_path)),
      ui_(ui) {
    if (::pipe(wake_pipe_) == 0) {
        for (int i = 0; i < 2; ++i) {
            ::fcntl(wake_pipe_[i], F_SETFD, FD_CLOEXEC);
            int fl = ::fcntl(wake_pipe_[i], F_GETFL, 0);
            if (fl >= 0) ::fcntl(wake_pipe_[i], F_SETFL, fl | O_NONBLOCK);
        }
    }
}

EglAppHost::~EglAppHost() {
    stop();
    if (wake_pipe_[0] >= 0) ::close(wake_pipe_[0]);
    if (wake_pipe_[1] >= 0) ::close(wake_pipe_[1]);
}

bool EglAppHost::start() {
    if (thread_.joinable()) return true;
    stop_.store(false);
    thread_ = std::thread(&EglAppHost::render_loop, this);
    return true;
}

void EglAppHost::stop() {
    stop_.store(true);
    wake();
    if (thread_.joinable()) thread_.join();
}

void EglAppHost::wake() {
    if (wake_pipe_[1] >= 0) {
        char b = 1;
        ssize_t r = ::write(wake_pipe_[1], &b, 1);
        (void)r;
    }
}

void EglAppHost::push_video_frame(std::shared_ptr<DecodedVideoFrame> frame) {
    {
        std::lock_guard<std::mutex> lk(frame_mu_);
        latest_frame_ = std::move(frame);
        ++frame_gen_;
    }
    wake();
}

void EglAppHost::clear_video() {
    {
        std::lock_guard<std::mutex> lk(frame_mu_);
        latest_frame_.reset();
        ++frame_gen_;
    }
    wake();
}

WindowState EglAppHost::window_state() const {
    std::lock_guard<std::mutex> lk(state_mu_);
    return state_;
}

void EglAppHost::render_loop() {
    ::prctl(PR_SET_NAME, "hg-egl", 0, 0, 0);
    ::setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);

    Display* d = nullptr;
    while (!stop_.load()) {
        d = XOpenDisplay(nullptr);
        if (d) break;
        HG_LOGW(kTag, "XOpenDisplay failed, retrying...");
        for (int i = 0; i < 10 && !stop_.load(); ++i) ::usleep(100000);
    }
    if (!d) return;

    int scr = DefaultScreen(d);
    Window root = RootWindow(d, scr);
    EGLDisplay edpy = eglGetDisplay(reinterpret_cast<EGLNativeDisplayType>(d));
    EGLint emaj = 0, emin = 0;
    if (edpy == EGL_NO_DISPLAY || !eglInitialize(edpy, &emaj, &emin)) {
        HG_LOGE(kTag, "eglInitialize failed");
        XCloseDisplay(d);
        return;
    }
    eglBindAPI(EGL_OPENGL_ES_API);

    const EGLint cfg_attrs[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT | EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 0,
        EGL_NONE
    };
    EGLConfig cfg = nullptr;
    EGLint ncfg = 0;
    if (!eglChooseConfig(edpy, cfg_attrs, &cfg, 1, &ncfg) || ncfg < 1) {
        eglTerminate(edpy);
        XCloseDisplay(d);
        return;
    }
    EGLint vid = 0;
    eglGetConfigAttrib(edpy, cfg, EGL_NATIVE_VISUAL_ID, &vid);
    XVisualInfo vtmpl{};
    vtmpl.visualid = static_cast<VisualID>(vid);
    int nvis = 0;
    XVisualInfo* vinfo = XGetVisualInfo(d, VisualIDMask, &vtmpl, &nvis);
    if (!vinfo) { eglTerminate(edpy); XCloseDisplay(d); return; }
    Visual* visual = vinfo->visual;
    int depth = vinfo->depth;
    XFree(vinfo);

    Colormap cmap = XCreateColormap(d, root, visual, AllocNone);
    const EGLint pbuf_attrs[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
    EGLSurface pbuf = eglCreatePbufferSurface(edpy, cfg, pbuf_attrs);
    const EGLint ctx_attrs[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    EGLContext ctx = eglCreateContext(edpy, cfg, EGL_NO_CONTEXT, ctx_attrs);
    if (pbuf == EGL_NO_SURFACE || ctx == EGL_NO_CONTEXT || !eglMakeCurrent(edpy, pbuf, pbuf, ctx)) {
        HG_LOGE(kTag, "EGL context init failed");
        eglTerminate(edpy);
        XFreeColormap(d, cmap);
        XCloseDisplay(d);
        return;
    }

    VideoGl video_gl;
    video_gl.init();
    ui_.init_gl(font_path_);

    int listen_fd = create_unix_server(shell_sock_path_);
    if (listen_fd < 0) {
        HG_LOGE(kTag, "Cannot bind shell socket %s", shell_sock_path_.c_str());
        ui_.shutdown_gl();
        video_gl.destroy();
        eglTerminate(edpy);
        XFreeColormap(d, cmap);
        XCloseDisplay(d);
        return;
    }

    HG_LOGI(kTag, "EGL %d.%d ready (%s) [Direct Composite: %s, sock=%s]",
            emaj, emin, reinterpret_cast<const char*>(glGetString(GL_RENDERER)),
            kWinName, shell_sock_path_.c_str());

    Window win = None;
    EGLSurface surf = EGL_NO_SURFACE;
    int win_w = 1920, win_h = 1200;
    bool maximized = true;
    bool render_active = false;
    int owner_fd = -1;
    std::string owner_buf;
    VideoViewport last_vp;
    uint64_t last_i2v_ms = 0;

    auto close_win = [&]() {
        if (surf != EGL_NO_SURFACE) {
            eglMakeCurrent(edpy, pbuf, pbuf, ctx);
            eglDestroySurface(edpy, surf);
            surf = EGL_NO_SURFACE;
        }
        if (win != None) {
            XUnmapWindow(d, win);
            XDestroyWindow(d, win);
            XSync(d, False);
            win = None;
        }
        render_active = false;
        ui_.on_window_hidden();
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            state_.visible = false;
        }
    };

    auto open_win = [&](int w, int h, unsigned long shell_pid) -> bool {
        close_win();
        win_w = std::clamp(w, 320, 4096);
        win_h = std::clamp(h, 240, 4096);
        maximized = (win_w >= 1600);

        XSetWindowAttributes swa{};
        swa.colormap = cmap;
        swa.background_pixel = 0x10131a;
        swa.event_mask = StructureNotifyMask | ExposureMask;
        win = XCreateWindow(d, root, 10000, 0,
                            static_cast<unsigned int>(win_w), static_cast<unsigned int>(win_h),
                            0, depth, InputOutput, visual,
                            CWColormap | CWBackPixel | CWEventMask, &swa);
        if (win == None) return false;

        XStoreName(d, win, kWinName);
        Atom net_wm_name = XInternAtom(d, "_NET_WM_NAME", False);
        Atom utf8 = XInternAtom(d, "UTF8_STRING", False);
        XChangeProperty(d, win, net_wm_name, utf8, 8, PropModeReplace,
                        reinterpret_cast<const unsigned char*>(kWinName),
                        static_cast<int>(std::strlen(kWinName)));
        Atom net_wm_pid = XInternAtom(d, "_NET_WM_PID", False);
        unsigned long pid_prop = shell_pid ? shell_pid : static_cast<unsigned long>(::getpid());
        XChangeProperty(d, win, net_wm_pid, XA_CARDINAL, 32, PropModeReplace,
                        reinterpret_cast<const unsigned char*>(&pid_prop), 1);
        XClassHint cls{const_cast<char*>("chromium-browser"), const_cast<char*>("Chromium-browser")};
        XSetClassHint(d, win, &cls);
        XSizeHints hints{};
        hints.flags = USPosition | USSize;
        hints.x = 10000; hints.y = 0; hints.width = win_w; hints.height = win_h;
        XSetWMNormalHints(d, win, &hints);

        surf = eglCreateWindowSurface(edpy, cfg, static_cast<EGLNativeWindowType>(win), nullptr);
        if (surf == EGL_NO_SURFACE || !eglMakeCurrent(edpy, surf, surf, ctx)) {
            close_win();
            return false;
        }
        eglSwapInterval(edpy, 0);
        XMapWindow(d, win);
        XSync(d, False);
        render_active = true;
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            state_.visible = true;
            state_.maximized = maximized;
            state_.rect = ScreenRect{0, 0, win_w, win_h};
        }
        HG_LOGI(kTag, "Composite window OPEN '%s' %dx%d (maximized=%d)", kWinName, win_w, win_h, maximized ? 1 : 0);
        return true;
    };

    auto handle_cmd = [&](int fd, const std::string& line, bool& keep) {
        keep = false;
        if (line.rfind("OPEN ", 0) == 0) {
            int w = 1920, h = 1200;
            unsigned long spid = 0;
            std::sscanf(line.c_str() + 5, "%d %d %lu", &w, &h, &spid);
            if (owner_fd >= 0 && owner_fd != fd) { ::close(owner_fd); owner_fd = -1; owner_buf.clear(); }
            if (open_win(w, h, spid)) {
                owner_fd = fd;
                owner_buf.clear();
                keep = true;
                ssize_t r = ::write(fd, "OK\n", 3); (void)r;
            } else {
                ssize_t r = ::write(fd, "ERR\n", 4); (void)r;
            }
        } else if (line == "CLOSE") {
            close_win();
            ssize_t r = ::write(fd, "BYE\n", 4); (void)r;
        } else if (line == "WAKE") {
            render_active = true;
            std::lock_guard<std::mutex> lk(state_mu_);
            state_.visible = (win != None);
        } else if (line == "PAUSE") {
            render_active = false;
            ui_.on_window_hidden();
            std::lock_guard<std::mutex> lk(state_mu_);
            state_.visible = false;
        }
    };

    int xfd = ConnectionNumber(d);
    while (!stop_.load()) {
        // Drain X11 ConfigureNotify (QtCar resize when switching Fullscreen <-> Card)
        while (XPending(d) > 0) {
            XEvent ev{};
            XNextEvent(d, &ev);
            if (ev.type == ConfigureNotify && ev.xconfigure.window == win) {
                if (ev.xconfigure.width != win_w || ev.xconfigure.height != win_h) {
                    win_w = std::clamp(ev.xconfigure.width, 320, 4096);
                    win_h = std::clamp(ev.xconfigure.height, 240, 4096);
                    maximized = (win_w >= 1600);
                    HG_LOGI(kTag, "Window resized to %dx%d (maximized=%d)", win_w, win_h, maximized ? 1 : 0);
                }
            }
        }

        // Poll i2v geometry every ~120ms while window open
        uint64_t tnow = now_ms();
        if (win != None && tnow - last_i2v_ms >= 120) {
            last_i2v_ms = tnow;
            ScreenRect area{};
            std::vector<ScreenRect> occs;
            if (parse_i2v_geom(geom_path_, area, occs)) {
                std::lock_guard<std::mutex> lk(state_mu_);
                state_.visible = render_active && area.w > 0 && area.h > 0;
                state_.maximized = maximized;
                state_.rect = area;
                state_.occlusions = std::move(occs);
            }
        }

        // Render frame at ~60Hz while visible
        if (win != None && surf != EGL_NO_SURFACE && render_active) {
            std::shared_ptr<DecodedVideoFrame> frame;
            uint64_t fgen = 0;
            {
                std::lock_guard<std::mutex> lk(frame_mu_);
                frame = latest_frame_;
                fgen = frame_gen_;
            }
            glViewport(0, 0, win_w, win_h);
            glDisable(GL_SCISSOR_TEST);
            glClearColor(0.06f, 0.07f, 0.09f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);

            bool has_vid = (frame && frame->width > 0 && frame->height > 0);
            if (has_vid && last_vp.active) {
                video_gl.draw_in_viewport(edpy, win_h, last_vp, frame, fgen);
            }
            glViewport(0, 0, win_w, win_h);
            last_vp = ui_.render_frame(win_w, win_h, maximized, has_vid);
            eglSwapBuffers(edpy, surf);
        }

        // Wait on wake_pipe, listen_fd, owner_fd, xfd
        struct pollfd fds[4];
        int nfds = 0;
        fds[nfds++] = {wake_pipe_[0], POLLIN, 0};
        fds[nfds++] = {listen_fd, POLLIN, 0};
        fds[nfds++] = {xfd, POLLIN, 0};
        int owner_slot = -1;
        if (owner_fd >= 0) {
            owner_slot = nfds;
            fds[nfds++] = {owner_fd, POLLIN, 0};
        }

        int timeout_ms = (win != None && render_active) ? 16 : 200;
        if (::poll(fds, nfds, timeout_ms) > 0) {
            if (fds[0].revents & POLLIN) {
                char tmp[64];
                while (::read(wake_pipe_[0], tmp, sizeof(tmp)) > 0) {}
            }
            if (fds[1].revents & POLLIN) {
                int cfd = ::accept(listen_fd, nullptr, nullptr);
                if (cfd >= 0) {
                    char buf[256] = {};
                    struct pollfd cp{cfd, POLLIN, 0};
                    if (::poll(&cp, 1, 200) > 0) {
                        ssize_t n = ::read(cfd, buf, sizeof(buf) - 1);
                        if (n > 0) {
                            std::string line(buf, static_cast<size_t>(n));
                            while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
                            bool keep = false;
                            handle_cmd(cfd, line, keep);
                            if (!keep) ::close(cfd);
                        } else ::close(cfd);
                    } else ::close(cfd);
                }
            }
            if (owner_slot >= 0 && (fds[owner_slot].revents & (POLLIN | POLLHUP | POLLERR))) {
                char buf[256];
                ssize_t n = ::read(owner_fd, buf, sizeof(buf));
                if (n <= 0) {
                    ::close(owner_fd);
                    owner_fd = -1;
                    owner_buf.clear();
                    close_win();
                } else {
                    owner_buf.append(buf, static_cast<size_t>(n));
                    size_t nl;
                    while ((nl = owner_buf.find('\n')) != std::string::npos) {
                        std::string line = owner_buf.substr(0, nl);
                        owner_buf.erase(0, nl + 1);
                        if (!line.empty() && line.back() == '\r') line.pop_back();
                        bool keep = false;
                        handle_cmd(owner_fd, line, keep);
                        if (line == "CLOSE") {
                            ::close(owner_fd);
                            owner_fd = -1;
                            owner_buf.clear();
                            break;
                        }
                    }
                }
            }
        }
    }

    if (owner_fd >= 0) ::close(owner_fd);
    close_win();
    ::close(listen_fd);
    ::unlink(shell_sock_path_.c_str());
    ui_.shutdown_gl();
    video_gl.destroy();
    eglMakeCurrent(edpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroySurface(edpy, pbuf);
    eglDestroyContext(edpy, ctx);
    eglTerminate(edpy);
    XFreeColormap(d, cmap);
    XCloseDisplay(d);
}

} // namespace hg
