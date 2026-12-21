// fetch [-i] [-e] [-k] [--ca FILE] [-o FILE] [-d FILE] [-H FILE] [-t SECS] URL
//                                     get a page over HTTP or HTTPS, or post to it
//
// URL is [http://|https://]HOST[:PORT][/PATH]. The body goes to the
// screen, or to FILE with -o; -i prints the response headers first.
// Redirects are followed, five at most, from either scheme to the
// other. An error status (400 and up) is reported and its body left
// unread, unless -e asks for it too (an API's error says what went
// wrong in its body); the exit status is 1 either way.
//
// -d FILE sends a POST with FILE's contents as the body. A 307 or 308
// redirect sends it again to the new place; 301, 302 and 303 turn it
// into a GET, as browsers do. -H FILE adds the header lines in FILE
// ("Name: value", one a line) to the request; FILE "-" reads them from
// standard input, which keeps a secret such as an API key out of the
// task table, where the arguments of every program can be read. Those
// headers (and a body that would be sent again) never leave the origin
// they were given for: a redirect to another host, another port, or
// from https to http is refused, since the headers are usually a key. -t
// gives up when the server is quiet for SECS seconds instead of 30
// (a server that thinks before it answers may need longer).
//
// https is TLS 1.3 (lib/tls.h), and the server must prove who it is: a
// certificate for the name in the URL, on a path to one of the roots in
// /roots.pem (Mozilla's list), checked against the clock (lib/x509.h).
// --ca FILE trusts the certificates in FILE (PEM) in their place; -k
// skips the check, and fetch says on every such connection that nothing
// proves who is at the other end.
#include "ulib.h"
#include "dns.h"
#include "dial.h"
#include "tls.h"
#include "x509.h"

#define IDLE_MS 30000        // give up when the server goes quiet this long, unless -t says otherwise
#define MAX_REDIRECTS 5
#define MAX_BODY (16u << 20)  // -d: the most fetch will send
#define MAX_EXTRA 8192        // -H: the most header text

static int usage(void) {
    dprintf(STDERR_FILENO, "usage: fetch [-i] [-e] [-k] [--ca FILE] [-o FILE] [-d FILE] [-H FILE] [-t SECS] URL\n");
    return 2;
}

static int idle_ms = IDLE_MS;

static char host[256], path[1024];
static uint32_t port;
static int secure;           // https
static char hdr[8192];       // the response headers, then the first of the body
static char buf[4096];

static int prefix(const char* s, const char* p) {  // p is lower case
    for (; *p; s++, p++) {
        char c = *s >= 'A' && *s <= 'Z' ? (char)(*s + 32) : *s;
        if (c != *p) return 0;
    }
    return 1;
}

// Some other scheme ("ftp://..."): letters, then "://".
static int strstr_scheme(const char* s) {
    const char* p = s;
    while ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z')) p++;
    return p > s && p[0] == ':' && p[1] == '/' && p[2] == '/';
}

// A number at the start of s, ended by anything but a digit: 0, or -1.
static int parse_uint_prefix(const char* s, uint32_t* out) {
    uint64_t v = 0;
    const char* p = s;
    for (; *p >= '0' && *p <= '9' && p - s < 10; p++) v = v * 10 + (uint32_t)(*p - '0');
    if (p == s || (*p >= '0' && *p <= '9') || v > 0xFFFFFFFFu) return -1;
    *out = (uint32_t)v;
    return 0;
}

// Take apart an absolute URL into host, port and path. 0, or a message.
static const char* parse_url(const char* url) {
    int https = prefix(url, "https://");
    if (https) url += 8;
    else if (prefix(url, "http://")) url += 7;
    else if (strstr_scheme(url)) return "only http and https URLs are supported";
    const char* end = url;
    while (*end && *end != '/' && *end != '?' && *end != '#') end++;
    const char* colon = 0;
    for (const char* p = url; p < end; p++)
        if (*p == ':') colon = p;
    const char* hend = colon ? colon : end;
    if (hend == url || hend - url >= (int)sizeof host) return "bad host name";
    memcpy(host, url, (size_t)(hend - url));
    host[hend - url] = 0;
    secure = https;
    port = https ? 443 : 80;
    if (colon) {
        char num[8];
        if (end - colon - 1 < 1 || end - colon - 1 >= (int)sizeof num) return "bad port";
        memcpy(num, colon + 1, (size_t)(end - colon - 1));
        num[end - colon - 1] = 0;
        if (parse_uint(num, &port) || port == 0 || port > 65535) return "bad port";
    }
    const char* rest = *end == '/' ? end : "/";
    uint32_t n = 0;
    if (*end != '/' && *end == '?') path[n++] = '/';
    if (*end == '?') rest = end;
    for (; *rest && *rest != '#' && n < sizeof path - 1; rest++) path[n++] = *rest;
    if (*rest && *rest != '#') return "URL too long";
    path[n] = 0;
    return 0;
}

static int same_name(const char* a, const char* b) {  // host names, ignoring case
    for (; *a && *b; a++, b++) {
        char x = *a >= 'A' && *a <= 'Z' ? (char)(*a + 32) : *a;
        char y = *b >= 'A' && *b <= 'Z' ? (char)(*b + 32) : *b;
        if (x != y) return 0;
    }
    return *a == *b;
}

// Follow a Location: an absolute URL, //host/path, /path, or relative
// to the page that sent it. All but the first keep the page's scheme.
static const char* follow(const char* loc) {
    static char url[1310];
    const char* scheme = secure ? "https" : "http";
    if (loc[0] == '/' && loc[1] == '/') {
        snprintf(url, sizeof url, "%s:%s", scheme, loc);
        return parse_url(url);
    }
    if (prefix(loc, "http://") || prefix(loc, "https://") || strstr_scheme(loc)) return parse_url(loc);
    char hp[310];
    snprintf(hp, sizeof hp, "%s://%s:%u", scheme, host, port);
    if (loc[0] == '/') snprintf(url, sizeof url, "%s%s", hp, loc);
    else {
        char* q = strchr(path, '?');
        if (q) *q = 0;
        char* slash = strrchr(path, '/');
        slash[1] = 0;
        snprintf(url, sizeof url, "%s%s%s", hp, path, loc);
    }
    return parse_url(url);
}

// The connection: a socket, and for https a TLS session on top of it,
// which reads and writes the socket through the three functions below.
static int sock = -1;
static tls_t* tls;

// Some of what the server sent, waiting no longer than IDLE_MS for it.
static int sock_read(void* ctx, void* p, uint32_t n) {
    (void)ctx;
    pollfd_t pf = { sock, POLLIN, 0 };
    int r = sys_pollfd(&pf, 1, idle_ms);
    if (r < 0) return r;
    if (r == 0) return -ETIMEDOUT;
    return sys_read(sock, p, n);
}

static int sock_write(void* ctx, const void* p, uint32_t n) {
    (void)ctx;
    for (uint32_t done = 0; done < n;) {
        int r = sys_write(sock, (const char*)p + done, n - done);
        if (r < 0) return r;
        done += (uint32_t)r;
    }
    return 0;
}

static int sock_random(void* ctx, void* p, uint32_t n) {
    (void)ctx;
    int r = sys_random(p, n);
    return r < 0 ? r : 0;
}

// Read some of the response: how many bytes, 0 at its end, or an error
// (tls_strerror has the words for it, either way).
static int read_some(char* p, uint32_t n) {
    return tls ? tls_read(tls, p, n) : sock_read(0, p, n);
}

static int write_all(const char* p, uint32_t n) {
    if (!tls) return sock_write(0, p, n);
    int r = tls_write(tls, p, n);
    return r < 0 ? r : 0;
}

// Write all of a piece of the body. A disk with no room left takes part
// of it, and says why only when asked for the rest. 0, or a negative errno.
static int put_out(int fd, const char* p, uint32_t n) {
    while (n) {
        int w = sys_write(fd, p, n);
        if (w <= 0) return w ? w : -EIO;
        p += w;
        n -= (uint32_t)w;
    }
    return 0;
}

static void hang_up(void) {
    if (tls) {
        tls_close(tls);  // tells the server nothing was cut short
        tls_free(tls);
        tls = 0;
    }
    sys_close(sock);
    sock = -1;
}

// Who to trust: the roots, or the --ca file, read once, on the first
// https connection; or nobody, with -k.
#define ROOTS_FILE "/roots.pem"
#define MAX_PEM (4u << 20)  // the roots are some 200 KB

static const char* ca_file = ROOTS_FILE;
static int insecure;
static x509_roots_t roots;
static x509_policy_t policy;

// Reads the PEM file of trusted certificates and the clock. 0, or a message.
static const char* load_trust(void) {
    static char msg[160];
    if (roots.n) return 0;
    dirent_t d;
    int fd = sys_stat(ca_file, &d);
    if (fd == 0 && (d.flags & DIRENT_DIR)) fd = -EISDIR;
    if (fd == 0 && d.size > MAX_PEM) fd = -EFBIG;
    if (fd == 0) fd = sys_open(ca_file, O_RDONLY);
    char* pem = 0;
    uint32_t len = 0;
    if (fd >= 0) {
        pem = malloc(d.size + 1);
        if (!pem) {
            sys_close(fd);
            return "out of memory";
        }
        for (int r; len < d.size && (r = sys_read(fd, pem + len, d.size - len)) > 0;) len += (uint32_t)r;
        sys_close(fd);
    }
    if (fd < 0) {
        snprintf(msg, sizeof msg, "%s: %s", ca_file, strerror(fd));
        return msg;
    }
    int n = x509_roots_add_pem(&roots, pem, len);
    free(pem);
    if (n < 0) return "out of memory";
    if (n == 0) {
        snprintf(msg, sizeof msg, "%s: no certificates in it that can be trusted", ca_file);
        return msg;
    }
    rtc_time_t now;
    sys_time(&now);
    policy.roots = &roots;
    policy.now = x509_time(now.year, now.month, now.day, now.hour, now.min, now.sec);
    policy.max_depth = X509_MAX_DEPTH;
    policy.leaf_ku = X509_KU_DIGITAL_SIGNATURE;
    return 0;
}

// The handshake; with -k, the warning that goes with it.
static int start_tls(void) {
    static const tls_io_t io = { sock_read, sock_write, sock_random, 0 };
    static char warned[sizeof host];
    tls = tls_new(&io);
    if (!tls) return TLS_E_NOMEM;
    if (!insecure) tls_set_verify(tls, x509_tls_verify, &policy);
    int r = tls_connect(tls, host);
    if (r < 0) return r;
    if (!tls_peer_verified(tls) && strcmp(warned, host)) {
        dprintf(STDERR_FILENO,
                "fetch: warning: the certificate of %s was NOT checked. The connection is\n"
                "encrypted, but nothing proves who is at the other end.\n", host);
        memcpy(warned, host, sizeof warned);
    }
    return 0;
}

// The value of header `name` (lower case, with the colon), or 0.
static char* header(char* h, const char* name) {
    for (char* line = strchr(h, '\n'); line; line = strchr(line, '\n')) {
        line++;
        if (!prefix(line, name)) continue;
        char* v = line + strlen(name);
        while (*v == ' ' || *v == '\t') v++;
        return v;
    }
    return 0;
}

static void cut_line(char* v) {
    while (*v && *v != '\r' && *v != '\n') v++;
    *v = 0;
}

// A chunked body (RFC 9112 section 7.1): pieces, each after a line with
// its length in hex, then a piece of length 0 and maybe some trailing
// header lines, then an empty line.
enum { CK_SIZE, CK_LINE, CK_DATA, CK_CR, CK_LF, CK_TRAILER, CK_TRAILER_LINE, CK_DONE, CK_BAD };
static struct {
    int state, digits;
    uint32_t left;  // of the piece being read
} ck;

static int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    c |= 32;
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

// Takes the framing out of the n bytes at p, in place: how many bytes of
// the body are now at p (it may be none). Call it with each part of the
// response as it comes; ck.state is CK_DONE once the body has ended, or
// CK_BAD when the framing is wrong (what came before it still counts).
static int dechunk(char* p, int n) {
    int out = 0;
    for (int i = 0; i < n && ck.state < CK_DONE;) {
        char c = p[i];
        switch (ck.state) {
        case CK_SIZE: {
            int d = hex_digit(c);
            if (d >= 0) {
                if (++ck.digits > 8) ck.state = CK_BAD;  // more than fits, and more than anyone sends
                ck.left = ck.left << 4 | (uint32_t)d;
                i++;
            } else ck.state = ck.digits ? CK_LINE : CK_BAD;
            break;
        }
        case CK_LINE:  // the rest of the length's line: extensions, which nobody uses
            i++;
            if (c != '\n') break;
            ck.state = ck.left ? CK_DATA : CK_TRAILER;
            ck.digits = 0;
            break;
        case CK_DATA: {
            uint32_t take = (uint32_t)(n - i) < ck.left ? (uint32_t)(n - i) : ck.left;
            memmove(p + out, p + i, take);
            out += (int)take;
            i += (int)take;
            ck.left -= take;
            if (!ck.left) ck.state = CK_CR;
            break;
        }
        case CK_CR:  // the line end after a piece
            if (c == '\r') i++;
            ck.state = CK_LF;
            break;
        case CK_LF:
            i++;
            ck.state = c == '\n' ? CK_SIZE : CK_BAD;
            break;
        case CK_TRAILER:  // at the start of a line: an empty one is the end
            i++;
            if (c == '\n') ck.state = CK_DONE;
            else if (c != '\r') ck.state = CK_TRAILER_LINE;
            break;
        case CK_TRAILER_LINE:
            i++;
            if (c == '\n') ck.state = CK_TRAILER;
            break;
        }
    }
    return out;
}

// All of a file (or of standard input, for "-"), up to `max` bytes, in
// memory that ends with a 0. 0, or a message.
static const char* slurp(const char* name, uint32_t max, char** data, uint32_t* len) {
    static char msg[160];
    int fd = strcmp(name, "-") ? sys_open(name, O_RDONLY) : STDIN_FILENO;
    if (fd < 0) {
        snprintf(msg, sizeof msg, "%s: %s", name, strerror(fd));
        return msg;
    }
    // Read up to one byte past the limit: getting it means too much.
    uint32_t cap = 4096, n = 0;
    char* b = malloc(cap + 1);
    const char* e = b ? 0 : "out of memory";
    while (!e) {
        if (n == cap) {
            if (cap > max) break;
            cap = cap * 2 > max + 1 ? max + 1 : cap * 2;
            char* nb = realloc(b, cap + 1);
            if (!nb) { e = "out of memory"; break; }
            b = nb;
        }
        int r = sys_read(fd, b + n, cap - n);
        if (r == 0) break;
        if (r < 0) {
            snprintf(msg, sizeof msg, "%s: %s", name, strerror(r));
            e = msg;
        } else n += (uint32_t)r;
    }
    if (fd != STDIN_FILENO) sys_close(fd);
    if (!e && n > max) {
        snprintf(msg, sizeof msg, "%s: more than %u bytes", name, max);
        e = msg;
    }
    if (e) {
        free(b);
        return e;
    }
    b[n] = 0;
    *data = b;
    *len = n;
    return 0;
}

// Checks the -H lines and turns them into "Name: value\r\n" each, in
// `out`. 0, or a message.
static const char* header_lines(const char* in, uint32_t len, char* out, uint32_t size) {
    uint32_t o = 0;
    for (uint32_t i = 0; i < len;) {
        uint32_t j = i;
        while (j < len && in[j] != '\n') j++;
        uint32_t e = j;
        if (e > i && in[e - 1] == '\r') e--;
        if (e > i) {
            uint32_t colon = 0;
            for (uint32_t k = i; k < e; k++) {
                unsigned char c = (unsigned char)in[k];
                if (c < 32 && c != '\t') return "a header line has a control character in it";
                if (c == ':' && !colon) colon = k;
            }
            if (!colon || colon == i) return "a header line is not \"Name: value\"";
            for (uint32_t k = i; k < colon; k++)
                if (in[k] == ' ' || in[k] == '\t') return "a header name has a space in it";
            if (o + (e - i) + 2 >= size) return "the header lines are too long";
            memcpy(out + o, in + i, e - i);
            o += e - i;
            out[o++] = '\r';
            out[o++] = '\n';
        }
        i = j + 1;
    }
    out[o] = 0;
    return 0;
}

int main(int argc, char** argv) {
    int show = 0, error_body = 0;
    const char* out = 0;
    const char* url = 0;
    const char* body_file = 0;
    const char* header_file = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-i")) show = 1;
        else if (!strcmp(argv[i], "-e")) error_body = 1;
        else if (!strcmp(argv[i], "-d")) {
            if (++i == argc) return usage();
            body_file = argv[i];
        } else if (!strcmp(argv[i], "-H")) {
            if (++i == argc) return usage();
            header_file = argv[i];
        } else if (!strcmp(argv[i], "-t")) {
            uint32_t secs;
            if (++i == argc || parse_uint(argv[i], &secs) || secs == 0 || secs > 86400) return usage();
            idle_ms = (int)secs * 1000;
        } else if (!strcmp(argv[i], "-k")) insecure = 1;
        else if (!strcmp(argv[i], "--ca")) {
            if (++i == argc) return usage();
            ca_file = argv[i];
        } else if (!strcmp(argv[i], "-o")) {
            if (++i == argc) return usage();
            out = argv[i];
        } else if (argv[i][0] == '-' || url) return usage();
        else url = argv[i];
    }
    if (!url) return usage();
    const char* err = parse_url(url);
    if (err) {
        dprintf(STDERR_FILENO, "fetch: %s\n", err);
        return 1;
    }
    char* body = 0;
    uint32_t body_len = 0;
    if (body_file && (err = slurp(body_file, MAX_BODY, &body, &body_len))) {
        dprintf(STDERR_FILENO, "fetch: %s\n", err);
        return 1;
    }
    static char extra[MAX_EXTRA + 1];
    if (header_file) {
        char* h;
        uint32_t hlen;
        if ((err = slurp(header_file, MAX_EXTRA, &h, &hlen)) || (err = header_lines(h, hlen, extra, sizeof extra))) {
            dprintf(STDERR_FILENO, "fetch: %s%s\n", strcmp(header_file, "-") ? "" : "the headers: ", err);
            return 1;
        }
        free(h);
    }
    int post = body != 0;
    // Where the request was first aimed. Headers from -H and a POST body
    // are for this place only.
    char origin_host[sizeof host];
    memcpy(origin_host, host, sizeof host);
    uint32_t origin_port = port;
    int origin_secure = secure;

    uint32_t status = 0;
    int redirects = 0;
    for (;;) {
        uint32_t ip = 0;
        sock = dial(host, (int)port, 10000, &ip);
        if (sock < 0) {
            if (sock == -EINTR) return 1;
            if (ip) dprintf(STDERR_FILENO, "fetch: " IPV4_FMT " port %u: %s\n", IPV4_ARGS(ip), port, dns_strerror(sock));
            else dprintf(STDERR_FILENO, "fetch: %s: %s\n", host, dns_strerror(sock));
            return 1;
        }
        int r;
        if (secure && !insecure && (err = load_trust())) {
            dprintf(STDERR_FILENO, "fetch: %s\n", err);
            return 1;
        }
        if (secure && (r = start_tls()) < 0) {
            if (r != -EINTR) dprintf(STDERR_FILENO, "fetch: %s: %s\n", host, tls_strerror(r));
            if (r <= TLS_E_CERT_BAD && r >= TLS_E_CERT_SIGNATURE)
                dprintf(STDERR_FILENO, "fetch: (-k connects without checking, if you must)\n");
            return 1;
        }
        // HTTP/1.1, because plenty of servers now turn 1.0 away, but one
        // request per connection: the server is asked to close after it.
        const char* method = post ? "POST" : "GET";
        int n = port == (secure ? 443u : 80u) ? snprintf(buf, sizeof buf,
                                                         "%s %s HTTP/1.1\r\nHost: %s\r\n", method, path, host)
                                              : snprintf(buf, sizeof buf,
                                                         "%s %s HTTP/1.1\r\nHost: %s:%u\r\n", method, path, host, port);
        n += snprintf(buf + n, sizeof buf - (size_t)n,
                      "User-Agent: fetch (Ringtail OS)\r\nAccept: */*\r\nConnection: close\r\n");
        if (post) n += snprintf(buf + n, sizeof buf - (size_t)n, "Content-Length: %u\r\n", body_len);
        r = write_all(buf, (uint32_t)n);
        if (r >= 0 && extra[0]) r = write_all(extra, (uint32_t)strlen(extra));
        if (r >= 0) r = write_all("\r\n", 2);
        if (r >= 0 && post && body_len) r = write_all(body, body_len);
        if (r < 0) {
            dprintf(STDERR_FILENO, "fetch: %s\n", tls_strerror(r));
            return 1;
        }

        // The headers end at the first empty line. A status in the 100s
        // is an aside ("103 Early Hints"); the real response follows it.
        uint32_t have = 0, body_at;
        hdr[0] = 0;
        for (;;) {
            body_at = 0;
            for (uint32_t i = 0; i + 1 < have && !body_at; i++) {
                if (hdr[i] != '\n') continue;
                if (hdr[i + 1] == '\n') body_at = i + 2;
                else if (hdr[i + 1] == '\r' && i + 2 < have && hdr[i + 2] == '\n') body_at = i + 3;
            }
            if (body_at) {
                if (!prefix(hdr, "http/1.") || hdr[8] != ' ' || parse_uint_prefix(hdr + 9, &status)) {
                    dprintf(STDERR_FILENO, "fetch: not an HTTP response\n");
                    return 1;
                }
                if (status < 100 || status > 199 || status == 101) break;
                if (show) sys_write(STDOUT_FILENO, hdr, body_at);
                have -= body_at;
                memmove(hdr, hdr + body_at, have);
                hdr[have] = 0;
                continue;
            }
            if (have == sizeof hdr - 1) {
                dprintf(STDERR_FILENO, "fetch: response headers too long\n");
                return 1;
            }
            r = read_some(hdr + have, sizeof hdr - 1 - have);
            if (r <= 0) {
                if (r == -EINTR) return 1;
                dprintf(STDERR_FILENO, "fetch: %s\n", r ? tls_strerror(r) : "connection closed before a response");
                return 1;
            }
            have += (uint32_t)r;
            hdr[have] = 0;
        }
        // hdr holds the header block as a string (its last byte is
        // replaced by a 0); the body's first bytes, if any, are kept apart.
        static char early[sizeof hdr];
        uint32_t nearly = have - body_at;
        memcpy(early, hdr + body_at, nearly);
        hdr[body_at] = 0;
        if (show) sys_write(STDOUT_FILENO, hdr, body_at);

        char* loc = header(hdr, "location:");
        if (loc && (status == 301 || status == 302 || status == 303 || status == 307 || status == 308)) {
            cut_line(loc);
            hang_up();
            if (++redirects > MAX_REDIRECTS) {
                dprintf(STDERR_FILENO, "fetch: too many redirects\n");
                return 1;
            }
            if ((err = follow(loc))) {
                dprintf(STDERR_FILENO, "fetch: redirect to %s: %s\n", loc, err);
                return 1;
            }
            if (status != 307 && status != 308) post = 0;  // the others become a GET
            if ((extra[0] || post) && (secure != origin_secure || port != origin_port || !same_name(host, origin_host))) {
                dprintf(STDERR_FILENO,
                        "fetch: not following the redirect to %s: it leaves %s://%s:%u, and the %s "
                        "meant for that place only. Nothing was sent there.\n",
                        loc, origin_secure ? "https" : "http", origin_host, origin_port,
                        !post ? "-H headers were" : extra[0] ? "-H headers and body were" : "body was");
                return 1;
            }
            continue;
        }
        int failed_status = 0;
        if (status >= 400) {
            char reason[64];
            int k = 0;
            for (const char* c = hdr + 9; *c && *c != '\r' && *c != '\n' && k < (int)sizeof reason - 1; c++) reason[k++] = *c;
            reason[k] = 0;
            dprintf(STDERR_FILENO, "fetch: HTTP %s\n", reason);
            if (!error_body) return 1;
            failed_status = 1;
        }
        // Where the body ends: after a stated length, at the last chunk,
        // or, with neither, when the server closes the connection.
        uint32_t want = 0;
        int sized = 0, chunked = 0;
        char* te = header(hdr, "transfer-encoding:");
        char* cl = header(hdr, "content-length:");
        if (status == 204 || status == 304) sized = 1;  // these have no body at all
        else if (te) {
            cut_line(te);
            const char* rest = te + 7;
            while (prefix(te, "chunked") && (*rest == ' ' || *rest == '\t')) rest++;
            if (!prefix(te, "chunked") || *rest) {
                dprintf(STDERR_FILENO, "fetch: transfer encoding \"%s\" is not supported\n", te);
                return 1;
            }
            chunked = 1;
        } else if (cl) {
            if (parse_uint_prefix(cl, &want)) {
                cut_line(cl);
                dprintf(STDERR_FILENO, "fetch: a length of \"%s\" is not one it can take\n", cl);
                return 1;
            }
            sized = 1;
        }

        int fd = STDOUT_FILENO;
        if (out) {
            fd = sys_open(out, O_WRONLY | O_CREAT | O_TRUNC);
            if (fd < 0) {
                dprintf(STDERR_FILENO, "fetch: %s: %s\n", out, strerror(fd));
                return 1;
            }
        }
        uint32_t got = 0;
        int fail = 0;
        char* p = early;
        n = (int)nearly;
        memset(&ck, 0, sizeof ck);
        for (;;) {
            if (chunked && n > 0) n = dechunk(p, n);
            if (n > 0) {
                if (sized && got + (uint32_t)n > want) n = (int)(want - got);
                int w = put_out(fd, p, (uint32_t)n);
                if (w < 0) {
                    dprintf(STDERR_FILENO, "fetch: %s: %s\n", out ? out : "output", strerror(w));
                    fail = 1;
                    break;
                }
                got += (uint32_t)n;
            }
            if (chunked && ck.state == CK_BAD) {
                dprintf(STDERR_FILENO, "\nfetch: the chunked body is malformed\n");
                fail = 1;
                break;
            }
            if (sized ? got == want : chunked && ck.state == CK_DONE) break;
            n = read_some(buf, sizeof buf);
            p = buf;
            if (n > 0) continue;
            // The end, one way or another. TLS_E_EOF is a TLS connection
            // that stopped without the server saying it was done: for a
            // body with no other end that may be someone cutting it short.
            if (n == 0 || n == TLS_E_EOF) {
                if (sized) dprintf(STDERR_FILENO, "\nfetch: connection closed after %u of %u bytes\n", got, want);
                else if (chunked) dprintf(STDERR_FILENO, "\nfetch: connection closed before the end of the body\n");
                else if (n) dprintf(STDERR_FILENO, "\nfetch: the connection stopped before the server said it was done; "
                                                   "the page may be cut short\n");
                else break;
            } else if (n != -EINTR) dprintf(STDERR_FILENO, "\nfetch: %s\n", tls_strerror(n));
            fail = 1;
            break;
        }
        hang_up();
        if (out) {
            sys_close(fd);
            if (fail) sys_delete(out);
            else dprintf(STDERR_FILENO, "saved %u bytes to %s\n", got, out);
        }
        return fail || failed_status;
    }
}
