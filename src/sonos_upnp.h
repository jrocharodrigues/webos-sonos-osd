#pragma once
/* Lightweight Sonos UPnP SSDP + GENA Eventing + HTTP Keep-Alive GetVolume */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <string>
#include <vector>

struct SonosUpdate {
    int vol;      /* 0..100, or -1 if unknown */
    int mute;     /* 0/1, or -1 if unknown */
    bool from_direct;
};

typedef void (*SonosCallback)(int vol, int mute, bool from_direct, void *ctx);

struct SonosClient {
    std::string sonos_ip;
    int sonos_port = 1400;
    std::string tv_ip;
    std::string listen_ip;
    int listen_fd = -1;
    int listen_port = 0;
    int ctrl_fd = -1;
    std::string sid;
    long long last_sub_ms = 0;
    std::atomic<bool> active{false};
    std::atomic<bool> stop{false};
    std::atomic<long long> fast_poll_until_ms{0};
    std::atomic<int> pending_delta{0};
    std::atomic<int> desired_mute{-1};
    int fail_count = 0;
    int wake_r = -1;
    int wake_w = -1;
    SonosCallback cb = NULL;
    void *cb_ctx = NULL;
    pthread_t thr{};
    bool thr_started = false;

    static long long now_ms() {
        struct timeval tv;
        gettimeofday(&tv, NULL);
        return (long long)tv.tv_sec * 1000LL + tv.tv_usec / 1000;
    }

    static int connect_tcp(const char *ip, int port, int timeout_ms) {
        int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) return -1;
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        struct timeval tv;
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

        struct sockaddr_in sa{};
        sa.sin_family = AF_INET;
        sa.sin_port = htons((uint16_t)port);
        if (inet_pton(AF_INET, ip, &sa.sin_addr) != 1) {
            close(fd);
            return -1;
        }
        if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
            close(fd);
            return -1;
        }
        return fd;
    }

    static bool get_local_ip_for(const char *remote_ip, int port, std::string &out_ip) {
        int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        if (fd < 0) return false;
        struct sockaddr_in sa{};
        sa.sin_family = AF_INET;
        sa.sin_port = htons((uint16_t)port);
        inet_pton(AF_INET, remote_ip, &sa.sin_addr);
        bool ok = (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
        if (ok) {
            struct sockaddr_in local{};
            socklen_t len = sizeof(local);
            if (getsockname(fd, (struct sockaddr *)&local, &len) == 0) {
                char buf[64];
                if (inet_ntop(AF_INET, &local.sin_addr, buf, sizeof(buf))) {
                    out_ip = buf;
                } else ok = false;
            } else ok = false;
        }
        close(fd);
        return ok;
    }

    static bool http_get_simple(const char *ip, int port, const char *path, std::string &out) {
        int fd = connect_tcp(ip, port, 800);
        if (fd < 0) return false;
        char req[512];
        int n = snprintf(req, sizeof(req),
                         "GET %s HTTP/1.1\r\nHost: %s:%d\r\nConnection: close\r\n\r\n",
                         path, ip, port);
        if (send(fd, req, (size_t)n, 0) != n) { close(fd); return false; }
        char buf[2048];
        ssize_t r;
        out.clear();
        while ((r = recv(fd, buf, sizeof(buf), 0)) > 0) {
            out.append(buf, (size_t)r);
            if (out.size() > 32768) break;
        }
        close(fd);
        return !out.empty();
    }

    static bool is_soundbar_desc(const std::string &desc) {
        return desc.find("Beam") != std::string::npos ||
               desc.find("Arc") != std::string::npos ||
               desc.find("Ray") != std::string::npos ||
               desc.find("Playbar") != std::string::npos ||
               desc.find("Playbase") != std::string::npos ||
               desc.find("Soundbar") != std::string::npos;
    }

    static std::string load_cached_ip() {
        FILE *f = fopen("/home/root/.config/webos-sonos-osd.sonos_ip", "rb");
        if (!f) return "";
        char buf[64] = {0};
        size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
        while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' '))
            buf[--n] = '\0';
        return std::string(buf);
    }

    static void save_cached_ip(const std::string &ip) {
        if (ip.empty()) return;
        FILE *f = fopen("/home/root/.config/webos-sonos-osd.sonos_ip", "wb");
        if (!f) return;
        fprintf(f, "%s\n", ip.c_str());
        fclose(f);
    }

    static bool get_lan_ipv4(std::string &out_ip) {
        struct ifaddrs *ifa = NULL;
        if (getifaddrs(&ifa) != 0 || !ifa) return false;
        bool found = false;
        for (struct ifaddrs *p = ifa; p; p = p->ifa_next) {
            if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET) continue;
            if (!p->ifa_name || strcmp(p->ifa_name, "lo") == 0) continue;
            char buf[64];
            struct sockaddr_in *sin = (struct sockaddr_in *)p->ifa_addr;
            if (inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf))) {
                if (strncmp(buf, "127.", 4) == 0 || strncmp(buf, "169.254.", 8) == 0) continue;
                out_ip = buf;
                found = true;
                break;
            }
        }
        freeifaddrs(ifa);
        return found;
    }

    static void scan_subnet_sonos(std::vector<std::string> &candidates) {
        std::string my_ip;
        if (!get_lan_ipv4(my_ip)) return;
        size_t dot = my_ip.rfind('.');
        if (dot == std::string::npos) return;
        std::string prefix = my_ip.substr(0, dot + 1);

        for (int base = 1; base <= 254; base += 64) {
            int count = std::min(64, 255 - base);
            struct pollfd pfds[64];
            std::string ips[64];
            for (int i = 0; i < count; i++) {
                pfds[i].fd = -1;
                pfds[i].events = POLLOUT;
                pfds[i].revents = 0;
                char ipbuf[32];
                snprintf(ipbuf, sizeof(ipbuf), "%s%d", prefix.c_str(), base + i);
                if (my_ip == ipbuf) continue;
                ips[i] = ipbuf;
                int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
                if (fd < 0) continue;
                struct sockaddr_in sa{};
                sa.sin_family = AF_INET;
                sa.sin_port = htons(1400);
                inet_pton(AF_INET, ipbuf, &sa.sin_addr);
                int r = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
                if (r == 0 || (r < 0 && errno == EINPROGRESS)) {
                    pfds[i].fd = fd;
                } else {
                    close(fd);
                }
            }
            long long deadline = now_ms() + 180;
            while (true) {
                long long rem = deadline - now_ms();
                if (rem <= 0) break;
                int active_fds = 0;
                for (int i = 0; i < count; i++) if (pfds[i].fd >= 0) active_fds++;
                if (active_fds == 0) break;
                int pr = poll(pfds, (nfds_t)count, (int)rem);
                if (pr <= 0) break;
                for (int i = 0; i < count; i++) {
                    if (pfds[i].fd < 0 || !pfds[i].revents) continue;
                    int err = 0;
                    socklen_t elen = sizeof(err);
                    if ((pfds[i].revents & POLLOUT) &&
                        getsockopt(pfds[i].fd, SOL_SOCKET, SO_ERROR, &err, &elen) == 0 && err == 0) {
                        candidates.push_back(ips[i]);
                    }
                    close(pfds[i].fd);
                    pfds[i].fd = -1;
                }
            }
            for (int i = 0; i < count; i++) {
                if (pfds[i].fd >= 0) close(pfds[i].fd);
            }
        }
    }

    bool pick_best_sonos(const std::vector<std::string> &candidates) {
        std::string fallback;
        for (size_t i = 0; i < candidates.size(); i++) {
            std::string desc;
            if (!http_get_simple(candidates[i].c_str(), 1400, "/xml/device_description.xml", desc))
                continue;
            if (desc.find("Sonos") == std::string::npos) continue;
            if (fallback.empty()) fallback = candidates[i];
            if (is_soundbar_desc(desc)) {
                sonos_ip = candidates[i];
                if (get_local_ip_for(sonos_ip.c_str(), sonos_port, tv_ip)) {
                    save_cached_ip(sonos_ip);
                    return true;
                }
            }
        }
        if (!fallback.empty()) {
            sonos_ip = fallback;
            if (get_local_ip_for(sonos_ip.c_str(), sonos_port, tv_ip)) {
                save_cached_ip(sonos_ip);
                return true;
            }
        }
        return false;
    }

    bool discover_sonos() {
        /* 1. Fast unicast probe of last-known Sonos IP (immune to Wi-Fi multicast drops) */
        std::string cached = !sonos_ip.empty() ? sonos_ip : load_cached_ip();
        if (!cached.empty()) {
            std::string desc;
            if (http_get_simple(cached.c_str(), 1400, "/xml/device_description.xml", desc) &&
                desc.find("Sonos") != std::string::npos) {
                sonos_ip = cached;
                if (get_local_ip_for(sonos_ip.c_str(), sonos_port, tv_ip)) {
                    save_cached_ip(sonos_ip);
                    return true;
                }
            }
        }

        /* 2. SSDP multicast discovery */
        std::vector<std::string> candidates;
        int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        if (fd >= 0) {
            struct timeval tv{0, 600000};
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            std::string lan_ip;
            if (get_lan_ipv4(lan_ip)) {
                struct in_addr mif{};
                if (inet_pton(AF_INET, lan_ip.c_str(), &mif) == 1) {
                    setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &mif, sizeof(mif));
                }
            }

            const char *msearch =
                "M-SEARCH * HTTP/1.1\r\n"
                "HOST: 239.255.255.250:1900\r\n"
                "MAN: \"ssdp:discover\"\r\n"
                "MX: 1\r\n"
                "ST: urn:schemas-upnp-org:device:ZonePlayer:1\r\n\r\n";

            struct sockaddr_in dst{};
            dst.sin_family = AF_INET;
            dst.sin_port = htons(1900);
            inet_pton(AF_INET, "239.255.255.250", &dst.sin_addr);
            sendto(fd, msearch, strlen(msearch), 0, (struct sockaddr *)&dst, sizeof(dst));

            char buf[2048];
            for (int tries = 0; tries < 12; tries++) {
                struct sockaddr_in src{};
                socklen_t slen = sizeof(src);
                ssize_t r = recvfrom(fd, buf, sizeof(buf) - 1, 0, (struct sockaddr *)&src, &slen);
                if (r <= 0) break;
                buf[r] = '\0';
                if (strstr(buf, "Sonos")) {
                    char ipbuf[64];
                    if (inet_ntop(AF_INET, &src.sin_addr, ipbuf, sizeof(ipbuf))) {
                        std::string ip(ipbuf);
                        bool dup = false;
                        for (size_t i = 0; i < candidates.size(); i++) {
                            if (candidates[i] == ip) dup = true;
                        }
                        if (!dup) candidates.push_back(ip);
                    }
                }
            }
            close(fd);
        }
        if (!candidates.empty() && pick_best_sonos(candidates)) return true;

        /* 3. Unicast /24 port-1400 fallback when router drops SSDP multicast */
        candidates.clear();
        scan_subnet_sonos(candidates);
        return !candidates.empty() && pick_best_sonos(candidates);
    }

    bool start_gena_listener() {
        if (listen_fd >= 0 && listen_ip == tv_ip) return true;
        if (listen_fd >= 0) {
            close(listen_fd);
            listen_fd = -1;
            listen_port = 0;
            listen_ip.clear();
        }
        int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (fd < 0) return false;
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        struct sockaddr_in sa{};
        sa.sin_family = AF_INET;
        sa.sin_port = 0;
        inet_pton(AF_INET, tv_ip.c_str(), &sa.sin_addr);
        if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0 || listen(fd, 8) < 0) {
            close(fd);
            return false;
        }
        socklen_t len = sizeof(sa);
        if (getsockname(fd, (struct sockaddr *)&sa, &len) < 0) {
            close(fd);
            return false;
        }
        listen_fd = fd;
        listen_port = ntohs(sa.sin_port);
        listen_ip = tv_ip;
        return true;
    }

    bool subscribe_gena() {
        if (sonos_ip.empty() || listen_port <= 0) return false;
        int fd = connect_tcp(sonos_ip.c_str(), sonos_port, 1000);
        if (fd < 0) return false;
        char req[1024];
        int n;
        if (sid.empty()) {
            n = snprintf(req, sizeof(req),
                "SUBSCRIBE /MediaRenderer/RenderingControl/Event HTTP/1.1\r\n"
                "HOST: %s:%d\r\n"
                "CALLBACK: <http://%s:%d/notify>\r\n"
                "NT: upnp:event\r\n"
                "TIMEOUT: Second-1800\r\n\r\n",
                sonos_ip.c_str(), sonos_port, tv_ip.c_str(), listen_port);
        } else {
            n = snprintf(req, sizeof(req),
                "SUBSCRIBE /MediaRenderer/RenderingControl/Event HTTP/1.1\r\n"
                "HOST: %s:%d\r\n"
                "SID: %s\r\n"
                "TIMEOUT: Second-1800\r\n\r\n",
                sonos_ip.c_str(), sonos_port, sid.c_str());
        }
        bool ok = (send(fd, req, (size_t)n, 0) == n);
        char resp[2048];
        ssize_t r = ok ? recv(fd, resp, sizeof(resp) - 1, 0) : -1;
        close(fd);
        if (r <= 0) { sid.clear(); return false; }
        resp[r] = '\0';
        if (!strstr(resp, "200 OK")) { sid.clear(); return false; }
        const char *sp = strcasestr(resp, "\nSID:");
        if (sp) {
            sp += 5;
            while (*sp == ' ' || *sp == '\t') sp++;
            const char *ep = sp;
            while (*ep && *ep != '\r' && *ep != '\n') ep++;
            if (ep > sp) sid.assign(sp, (size_t)(ep - sp));
        }
        last_sub_ms = now_ms();
        return true;
    }

    static int parse_attr_int(const char *s, const char *key1, const char *key2) {
        const char *p = strstr(s, key1);
        if (!p && key2) p = strstr(s, key2);
        if (!p) return -1;
        const char *vp = strstr(p, "val=&quot;");
        int off = 10;
        if (!vp) { vp = strstr(p, "val=\""); off = 5; }
        if (!vp || vp - p > 80) return -1;
        return atoi(vp + off);
    }

    void handle_notify_client(int cfd) {
        struct timeval tv{0, 200000};
        setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        std::string data;
        char buf[4096];
        ssize_t r;
        int expected_total = -1;
        while ((r = recv(cfd, buf, sizeof(buf), 0)) > 0) {
            data.append(buf, (size_t)r);
            if (expected_total < 0) {
                size_t hdr_end = data.find("\r\n\r\n");
                if (hdr_end != std::string::npos) {
                    const char *cl = strcasestr(data.c_str(), "Content-Length:");
                    int content_len = cl ? atoi(cl + 15) : 0;
                    expected_total = (int)hdr_end + 4 + content_len;
                }
            }
            if (expected_total >= 0 && (int)data.size() >= expected_total) break;
            if (data.size() > 32768) break;
        }
        const char *ok_resp = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        send(cfd, ok_resp, strlen(ok_resp), 0);
        close(cfd);

        int vol = parse_attr_int(data.c_str(), "Volume channel=&quot;Master&quot;", "Volume channel=\"Master\"");
        int mute = parse_attr_int(data.c_str(), "Mute channel=&quot;Master&quot;", "Mute channel=\"Master\"");
        if ((vol >= 0 && vol <= 100) || (mute == 0 || mute == 1)) {
            if (cb) cb(vol, mute, false, cb_ctx);
        }
    }

    bool poll_get_volume(int &out_vol) {
        static const char *soap =
            "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
            "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
            "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
            "<s:Body><u:GetVolume xmlns:u=\"urn:schemas-upnp-org:service:RenderingControl:1\">"
            "<InstanceID>0</InstanceID><Channel>Master</Channel></u:GetVolume></s:Body></s:Envelope>";
        char req[1024];
        int req_len = snprintf(req, sizeof(req),
            "POST /MediaRenderer/RenderingControl/Control HTTP/1.1\r\n"
            "HOST: %s:%d\r\n"
            "CONTENT-TYPE: text/xml; charset=\"utf-8\"\r\n"
            "SOAPACTION: \"urn:schemas-upnp-org:service:RenderingControl:1#GetVolume\"\r\n"
            "CONNECTION: keep-alive\r\n"
            "CONTENT-LENGTH: %zu\r\n\r\n%s",
            sonos_ip.c_str(), sonos_port, strlen(soap), soap);

        for (int attempt = 0; attempt < 2; attempt++) {
            if (ctrl_fd >= 0) {
                char peek;
                ssize_t pr = recv(ctrl_fd, &peek, 1, MSG_PEEK | MSG_DONTWAIT);
                if (pr == 0 || (pr < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
                    close(ctrl_fd);
                    ctrl_fd = -1;
                }
            }
            if (ctrl_fd < 0) ctrl_fd = connect_tcp(sonos_ip.c_str(), sonos_port, 300);
            if (ctrl_fd < 0) return false;
            if (send(ctrl_fd, req, (size_t)req_len, MSG_NOSIGNAL) != req_len) {
                close(ctrl_fd); ctrl_fd = -1;
                continue;
            }
            std::string resp;
            char buf[2048];
            ssize_t r;
            while ((r = recv(ctrl_fd, buf, sizeof(buf), 0)) > 0) {
                resp.append(buf, (size_t)r);
                if (resp.find("</s:Envelope>") != std::string::npos) break;
                if (resp.size() > 16384) break;
            }
            const char *vp = strstr(resp.c_str(), "<CurrentVolume>");
            if (vp) {
                out_vol = atoi(vp + 15);
                return (out_vol >= 0 && out_vol <= 100);
            }
            close(ctrl_fd); ctrl_fd = -1;
        }
        return false;
    }

    bool soap_post(const char *action, const char *body_xml, std::string &resp) {
        char req[1280];
        int req_len = snprintf(req, sizeof(req),
            "POST /MediaRenderer/RenderingControl/Control HTTP/1.1\r\n"
            "HOST: %s:%d\r\n"
            "CONTENT-TYPE: text/xml; charset=\"utf-8\"\r\n"
            "SOAPACTION: \"urn:schemas-upnp-org:service:RenderingControl:1#%s\"\r\n"
            "CONNECTION: keep-alive\r\n"
            "CONTENT-LENGTH: %zu\r\n\r\n%s",
            sonos_ip.c_str(), sonos_port, action, strlen(body_xml), body_xml);

        for (int attempt = 0; attempt < 2; attempt++) {
            if (ctrl_fd >= 0) {
                char peek;
                ssize_t pr = recv(ctrl_fd, &peek, 1, MSG_PEEK | MSG_DONTWAIT);
                if (pr == 0 || (pr < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
                    close(ctrl_fd);
                    ctrl_fd = -1;
                }
            }
            if (ctrl_fd < 0) ctrl_fd = connect_tcp(sonos_ip.c_str(), sonos_port, 300);
            if (ctrl_fd < 0) return false;
            if (send(ctrl_fd, req, (size_t)req_len, MSG_NOSIGNAL) != req_len) {
                close(ctrl_fd); ctrl_fd = -1;
                continue;
            }
            resp.clear();
            char buf[2048];
            ssize_t r;
            while ((r = recv(ctrl_fd, buf, sizeof(buf), 0)) > 0) {
                resp.append(buf, (size_t)r);
                if (resp.find("</s:Envelope>") != std::string::npos) return true;
                if (resp.size() > 16384) break;
            }
            close(ctrl_fd); ctrl_fd = -1;
        }
        return false;
    }

    bool set_relative_volume_sync(int delta, int &out_vol) {
        out_vol = -1;
        if (delta > 5) delta = 5;
        if (delta < -5) delta = -5;
        if (delta == 0) return true;
        char xml[512];
        snprintf(xml, sizeof(xml),
            "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
            "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
            "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
            "<s:Body><u:SetRelativeVolume xmlns:u=\"urn:schemas-upnp-org:service:RenderingControl:1\">"
            "<InstanceID>0</InstanceID><Channel>Master</Channel>"
            "<Adjustment>%d</Adjustment></u:SetRelativeVolume></s:Body></s:Envelope>", delta);
        std::string resp;
        if (!soap_post("SetRelativeVolume", xml, resp)) return false;
        const char *vp = strstr(resp.c_str(), "<NewVolume>");
        if (vp) {
            int nv = atoi(vp + 11);
            if (nv >= 0 && nv <= 100) out_vol = nv;
        }
        return true;
    }

    bool set_mute_sync(bool mute) {
        char xml[512];
        snprintf(xml, sizeof(xml),
            "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
            "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
            "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
            "<s:Body><u:SetMute xmlns:u=\"urn:schemas-upnp-org:service:RenderingControl:1\">"
            "<InstanceID>0</InstanceID><Channel>Master</Channel>"
            "<DesiredMute>%d</DesiredMute></u:SetMute></s:Body></s:Envelope>", mute ? 1 : 0);
        std::string resp;
        return soap_post("SetMute", xml, resp);
    }

    static void *thread_main(void *arg) {
        SonosClient *self = (SonosClient *)arg;
        while (!self->stop.load()) {
            if (!self->active.load()) {
                if (self->discover_sonos() && self->start_gena_listener() && self->subscribe_gena()) {
                    self->active.store(true);
                    int v = -1;
                    if (self->poll_get_volume(v) && self->cb) {
                        self->cb(v, -1, false, self->cb_ctx);
                    }
                } else {
                    sleep(5);
                    continue;
                }
            }

            int delta = self->pending_delta.exchange(0);
            if (delta != 0) {
                int nv = -1;
                if (self->set_relative_volume_sync(delta, nv)) {
                    self->fail_count = 0;
                    if (nv >= 0 && nv <= 100 && self->cb) {
                        self->cb(nv, -1, true, self->cb_ctx);
                    }
                } else if (++self->fail_count >= 2) {
                    self->active.store(false);
                    self->sid.clear();
                    continue;
                }
            }
            int dm = self->desired_mute.exchange(-1);
            if (dm == 0 || dm == 1) {
                if (self->set_mute_sync(dm == 1)) {
                    self->fail_count = 0;
                } else if (++self->fail_count >= 2) {
                    self->active.store(false);
                    self->sid.clear();
                    continue;
                }
            }

            long long t = now_ms();
            if (t - self->last_sub_ms > 900000) {
                bool sub_ok = self->subscribe_gena();
                if (!sub_ok && self->sid.empty()) {
                    sub_ok = self->subscribe_gena();
                }
                if (!sub_ok && ++self->fail_count >= 2) {
                    self->active.store(false);
                    self->sid.clear();
                    continue;
                }
            }

            bool fast = (t < self->fast_poll_until_ms.load());
            int wait_ms = fast ? 35 : 500;
            struct pollfd pfds[2] = {
                {self->listen_fd, POLLIN, 0},
                {self->wake_r, POLLIN, 0}
            };
            int nfds = (self->wake_r >= 0) ? 2 : 1;
            int pr = poll(pfds, nfds, wait_ms);
            if (pr > 0) {
                if (pfds[0].revents & POLLIN) {
                    int cfd;
                    while ((cfd = accept4(self->listen_fd, NULL, NULL, SOCK_CLOEXEC)) >= 0) {
                        self->handle_notify_client(cfd);
                    }
                }
                if (nfds == 2 && (pfds[1].revents & POLLIN)) {
                    char tmp[64];
                    while (read(self->wake_r, tmp, sizeof(tmp)) > 0) {}
                    continue;
                }
            }

            if (fast) {
                int v = -1;
                if (self->poll_get_volume(v)) {
                    self->fail_count = 0;
                    if (self->cb) self->cb(v, -1, false, self->cb_ctx);
                } else if (++self->fail_count >= 2) {
                    self->active.store(false);
                    self->sid.clear();
                }
            }
        }
        return NULL;
    }

    void start(SonosCallback callback, void *ctx) {
        cb = callback;
        cb_ctx = ctx;
        int pfd[2];
        if (pipe2(pfd, O_NONBLOCK | O_CLOEXEC) == 0) {
            wake_r = pfd[0];
            wake_w = pfd[1];
        }
        stop.store(false);
        if (pthread_create(&thr, NULL, thread_main, this) == 0) {
            thr_started = true;
        }
    }

    void enqueue_volume_delta(int delta) {
        int cur = pending_delta.load();
        for (;;) {
            int next = cur + delta;
            if (next > 5) next = 5;
            if (next < -5) next = -5;
            if (pending_delta.compare_exchange_weak(cur, next)) break;
        }
        if (wake_w >= 0) { char b = 1; write(wake_w, &b, 1); }
    }

    void enqueue_mute(bool mute) {
        desired_mute.store(mute ? 1 : 0);
        if (wake_w >= 0) { char b = 1; write(wake_w, &b, 1); }
    }

    void trigger_fast_poll(long long duration_ms) {
        long long until = now_ms() + duration_ms;
        if (until > fast_poll_until_ms.load()) {
            fast_poll_until_ms.store(until);
        }
    }
};
