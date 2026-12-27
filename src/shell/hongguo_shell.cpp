// Lightweight native lifecycle sentinel for WebApp.tesla.hongguo (skips ~182MB Chromium).
// Delegates EGL Direct Composite rendering to hongguod via /run/thirdparty/hongguo/shell.sock.

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace {

int g_sig_pipe[2] = {-1, -1};

void on_signal(int) {
    if (g_sig_pipe[1] >= 0) {
        char b = 1;
        ssize_t r = ::write(g_sig_pipe[1], &b, 1);
        (void)r;
    }
}

bool sig_received() {
    if (g_sig_pipe[0] < 0) return false;
    struct pollfd p{g_sig_pipe[0], POLLIN, 0};
    return ::poll(&p, 1, 0) > 0 && (p.revents & POLLIN);
}

int connect_unix(const std::string& path, int timeout_ms) {
    if (path.empty() || path.size() >= sizeof(sockaddr_un::sun_path)) return -1;
    int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
    int rc = ::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    if (rc < 0 && errno == EINPROGRESS) {
        struct pollfd p{fd, POLLOUT, 0};
        if (::poll(&p, 1, timeout_ms) > 0 && (p.revents & POLLOUT)) {
            int err = 0;
            socklen_t elen = sizeof(err);
            if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) == 0 && err == 0) rc = 0;
        }
    }
    if (rc < 0) { ::close(fd); return -1; }
    return fd;
}

bool write_all(int fd, const char* data, size_t len, int timeout_ms) {
    size_t sent = 0;
    while (sent < len) {
        struct pollfd p{fd, POLLOUT, 0};
        if (::poll(&p, 1, timeout_ms) <= 0) return false;
        ssize_t n = ::write(fd, data + sent, len - sent);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            return false;
        }
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool read_line(int fd, std::string& out, int timeout_ms, bool watch_sig) {
    out.clear();
    char ch = 0;
    int elapsed = 0;
    while (elapsed < timeout_ms && out.size() < 128) {
        struct pollfd fds[2];
        int nfds = 1;
        fds[0] = {fd, POLLIN, 0};
        if (watch_sig && g_sig_pipe[0] >= 0) {
            fds[1] = {g_sig_pipe[0], POLLIN, 0};
            nfds = 2;
        }
        int step = (timeout_ms - elapsed > 50) ? 50 : (timeout_ms - elapsed);
        int rc = ::poll(fds, nfds, step);
        if (rc < 0) { if (errno == EINTR) continue; return false; }
        if (rc == 0) { elapsed += step; continue; }
        if (nfds == 2 && (fds[1].revents & POLLIN)) return false;
        if (fds[0].revents & (POLLERR | POLLNVAL)) return false;
        if (fds[0].revents & (POLLIN | POLLHUP)) {
            ssize_t n = ::read(fd, &ch, 1);
            if (n <= 0) return !out.empty();
            if (ch == '\n') return true;
            if (ch != '\r') out.push_back(ch);
        }
    }
    return false;
}

int run_notify(const std::string& sock_path, const std::string& cmd) {
    std::string msg = (cmd == "wake" || cmd == "WAKE") ? "WAKE\n" : (cmd == "pause" || cmd == "PAUSE") ? "PAUSE\n" : "";
    if (msg.empty()) return 2;
    int fd = connect_unix(sock_path, 100);
    if (fd < 0) return 0;
    write_all(fd, msg.c_str(), msg.size(), 100);
    ::close(fd);
    return 0;
}

int run_standalone_x11(const std::string& win_name, int width, int height) {
    Display* d = nullptr;
    for (int i = 0; i < 30 && !sig_received(); ++i) {
        d = XOpenDisplay(nullptr);
        if (d) break;
        ::usleep(100000);
    }
    if (!d) return 1;
    int scr = DefaultScreen(d);
    Window root = RootWindow(d, scr);
    XSetWindowAttributes swa{};
    swa.background_pixel = 0x10131a;
    swa.event_mask = ExposureMask | StructureNotifyMask;
    Window win = XCreateWindow(d, root, 10000, 0, static_cast<unsigned int>(width),
                               static_cast<unsigned int>(height), 0, CopyFromParent,
                               InputOutput, CopyFromParent, CWBackPixel | CWEventMask, &swa);
    XStoreName(d, win, win_name.c_str());
    Atom net_wm_name = XInternAtom(d, "_NET_WM_NAME", False);
    Atom utf8 = XInternAtom(d, "UTF8_STRING", False);
    XChangeProperty(d, win, net_wm_name, utf8, 8, PropModeReplace,
                    reinterpret_cast<const unsigned char*>(win_name.c_str()),
                    static_cast<int>(win_name.size()));
    XClassHint cls{const_cast<char*>("chromium-browser"), const_cast<char*>("Chromium-browser")};
    XSetClassHint(d, win, &cls);
    XMapWindow(d, win);
    XFlush(d);
    int xfd = ConnectionNumber(d);
    while (!sig_received()) {
        while (XPending(d) > 0) {
            XEvent ev{};
            XNextEvent(d, &ev);
            if (ev.type == DestroyNotify) goto done;
        }
        struct pollfd fds[2] = {{xfd, POLLIN, 0}, {g_sig_pipe[0], POLLIN, 0}};
        if (::poll(fds, 2, -1) < 0) continue;
        if (fds[1].revents & POLLIN) break;
    }
done:
    XDestroyWindow(d, win);
    XCloseDisplay(d);
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    std::string win_name = "WebApp.tesla.hongguo";
    std::string sock_path = "/run/thirdparty/hongguo/shell.sock";
    std::string notify_cmd;
    int width = 1180, height = 1040;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--name" && i + 1 < argc) win_name = argv[++i];
        else if (arg == "--width" && i + 1 < argc) width = std::atoi(argv[++i]);
        else if (arg == "--height" && i + 1 < argc) height = std::atoi(argv[++i]);
        else if (arg == "--socket" && i + 1 < argc) sock_path = argv[++i];
        else if (arg == "--notify" && i + 1 < argc) notify_cmd = argv[++i];
    }

    ::signal(SIGPIPE, SIG_IGN);
    if (!notify_cmd.empty()) return run_notify(sock_path, notify_cmd);
    if (::pipe(g_sig_pipe) != 0) return 1;
    for (int i = 0; i < 2; ++i) {
        ::fcntl(g_sig_pipe[i], F_SETFD, FD_CLOEXEC);
        int fl = ::fcntl(g_sig_pipe[i], F_GETFL, 0);
        if (fl >= 0) ::fcntl(g_sig_pipe[i], F_SETFL, fl | O_NONBLOCK);
    }

    struct sigaction sa{};
    sa.sa_handler = on_signal;
    ::sigemptyset(&sa.sa_mask);
    ::sigaction(SIGINT, &sa, nullptr);
    ::sigaction(SIGTERM, &sa, nullptr);

    bool delegated = false;
    int fd = -1;
    for (int attempt = 0; attempt < 15 && !sig_received(); ++attempt) {
        fd = connect_unix(sock_path, 80);
        if (fd >= 0) break;
        ::usleep(50000);
    }
    if (fd >= 0) {
        char cmd[128];
        int n = std::snprintf(cmd, sizeof(cmd), "OPEN %d %d %lu\n",
                              width, height, static_cast<unsigned long>(::getpid()));
        std::string reply;
        if (n > 0 && write_all(fd, cmd, static_cast<size_t>(n), 500) &&
            read_line(fd, reply, 2000, true) && reply == "OK") {
            delegated = true;
            while (!sig_received()) {
                if (fd >= 0) {
                    struct pollfd fds[2] = {{g_sig_pipe[0], POLLIN, 0}, {fd, POLLIN, 0}};
                    if (::poll(fds, 2, -1) < 0) continue;
                    if (fds[0].revents & POLLIN) break;
                    if (fds[1].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) {
                        char tmp[64];
                        if (::read(fd, tmp, sizeof(tmp)) <= 0) { ::close(fd); fd = -1; }
                    }
                } else {
                    struct pollfd p{g_sig_pipe[0], POLLIN, 0};
                    if (::poll(&p, 1, 250) > 0 && (p.revents & POLLIN)) break;
                    int nfd = connect_unix(sock_path, 80);
                    if (nfd >= 0) {
                        std::string r2;
                        if (write_all(nfd, cmd, static_cast<size_t>(n), 500) &&
                            read_line(nfd, r2, 2000, true) && r2 == "OK") {
                            fd = nfd;
                        } else {
                            ::close(nfd);
                        }
                    }
                }
            }
            if (fd >= 0) {
                write_all(fd, "CLOSE\n", 6, 300);
                std::string bye;
                read_line(fd, bye, 500, false);
                ::close(fd);
            }
        } else {
            ::close(fd);
        }
    }

    int rc = 0;
    if (!delegated && !sig_received()) rc = run_standalone_x11(win_name, width, height);
    ::close(g_sig_pipe[0]);
    ::close(g_sig_pipe[1]);
    return rc;
}
