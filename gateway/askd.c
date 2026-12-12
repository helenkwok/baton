/*
 * askd - the gateway's question service: routes an operator's question to one of ten read-only tools and
 * answers from /dev/bms, naming the points it used (no language model writes the answer).
 *
 *   askd -a ask.conf -c points.conf -k connections.conf -m router-v1.qgr [-n ask] [-t threshold] [-v]
 *
 * Requests, one per write (/dev/ask) or per line (TCP):
 *   ask <question>            route with the model (tools/router), then answer
 *   call <tool> [<argument>]  answer with that tool; the argument names a point, equipment or forecast target
 *   tools                     the tool names
 *   anything else             a question, as "ask"
 * The reply is one JSON object: tool, its probability and the runner-up (for "ask"), "answer" (text),
 * "points" (each value used, with quality, time and building-model element), "clarify" when the request
 * names nothing usable, or "error".
 *
 * /dev/ask: open read-write, write a request, read the reply (sh: exec 3<>/dev/ask; printf '%s\n' "..." >&3; cat <&3).
 * TCP: connection <n> (default "ask") in connections.conf gives port=<port> allow=<a.b.c.d[/len]>,...; a
 * connection from any other address is closed unanswered. One request per connection, 1 KiB at most, 5 s.
 *
 * Read-only by design: askd opens points O_RDONLY and uses only DCMD_BMS_READ, DCMD_BMS_PA and
 * DCMD_BMS_PA_ORIGIN. Run it as a
 * user outside bmsd's writers group (slm-gateway.xml: 1001:1001), so bmsd refuses writes whatever askd does.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

struct ask_ocb;
#define IOFUNC_OCB_T struct ask_ocb
#include <sys/iofunc.h>
#include <sys/dispatch.h>

#include "askcore.h"
#include "bms.h"
#include "router.h"

#define ASK_PATH "/dev/ask"
#define MAX_REQ 1024
#define MAX_ALLOW 8

struct ask_ocb {
    iofunc_ocb_t hdr;
    char *reply;
    size_t len, off;
};

static struct ask_site site;
static struct router *model;
static char model_name[64];
static double threshold;
static int verbose;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

/* ---- live values ---- */

static void refresh(void)
{
    site.now = (int64_t)time(NULL);
    for (int i = 0; i < site.npt; i++) {
        struct ask_pt *p = &site.pt[i];
        char path[160];
        snprintf(path, sizeof path, BMS_PREFIX "/%s", p->path);
        p->quality = ASK_Q_UNINIT;
        p->ts_sec = 0;
        p->cmd_priority = 0;
        p->pa_set = 0;
        int fd = open(path, O_RDONLY);
        if (fd == -1)
            continue;
        struct bms_value v;
        if (devctl(fd, DCMD_BMS_READ, &v, sizeof v, NULL) == EOK) {
            p->value = v.value;
            p->quality = v.quality;
            p->ts_sec = v.ts_sec;
            p->cmd_priority = v.cmd_priority;
            p->cmd_value = v.cmd_value;
        }
        struct bms_priority_array pa;
        if (p->writable && devctl(fd, DCMD_BMS_PA, &pa, sizeof pa, NULL) == EOK) {
            p->pa_set = pa.set;
            for (int k = 0; k < ASK_PRIORITIES && k < BMS_PRIORITIES; k++) {
                p->pa[k] = pa.value[k];
                p->pa_origin[k][0] = '\0';
                p->pa_ts[k] = 0;
                p->pa_exp[k] = 0;
            }
            struct bms_lease ls;            /* override review-by times (an older bmsd answers ENOSYS: none) */
            if (devctl(fd, DCMD_BMS_LEASE, &ls, sizeof ls, NULL) == EOK)
                for (int k = 0; k < ASK_PRIORITIES && k < BMS_PRIORITIES; k++)
                    p->pa_exp[k] = ls.expires[k];
            struct bms_pa_origin po;        /* who wrote each slot (an older bmsd answers ENOSYS: labels only) */
            if (devctl(fd, DCMD_BMS_PA_ORIGIN, &po, sizeof po, NULL) == EOK && po.cmd_seq == pa.cmd_seq)
                for (int k = 0; k < ASK_PRIORITIES && k < BMS_PRIORITIES; k++) {
                    snprintf(p->pa_origin[k], sizeof p->pa_origin[k], "%s", po.origin[k]);
                    p->pa_ts[k] = po.ts_sec[k];
                }
        }
        close(fd);
    }
}

/* ---- requests ---- */

static void error_reply(struct sbuf *o, const char *msg)
{
    sb_printf(o, "{\"error\":");
    sb_json(o, msg);
    sb_printf(o, "}\n");
}

static void handle(const char *req_in, struct sbuf *o)
{
    char req[MAX_REQ + 1];
    snprintf(req, sizeof req, "%s", req_in);
    size_t n = strlen(req);
    while (n && (req[n - 1] == '\n' || req[n - 1] == '\r' || req[n - 1] == ' '))
        req[--n] = 0;
    const char *q = req;
    while (*q == ' ')
        q++;
    pthread_mutex_lock(&lock);
    if (!strcmp(q, "tools")) {
        sb_printf(o, "{\"tools\":[");
        for (int t = 0; t < ask_ntools; t++)
            sb_printf(o, "%s\"%s\"", t ? "," : "", ask_tools[t]);
        sb_printf(o, "]}\n");
    } else if (!strncmp(q, "call ", 5)) {
        char tool[40];
        const char *arg = q + 5;
        size_t tl = strcspn(arg, " ");
        snprintf(tool, sizeof tool, "%.*s", (int)(tl < sizeof tool ? tl : sizeof tool - 1), arg);
        arg += tl;
        while (*arg == ' ')
            arg++;
        refresh();
        size_t mark = o->n;
        sb_printf(o, "{\"tool\":\"%s\",", tool);
        if (ask_answer(&site, tool, arg, o)) {
            o->n = mark;
            if (o->b)
                o->b[mark] = 0;
            error_reply(o, "unknown tool; send \"tools\" for the list");
        } else {
            sb_printf(o, "}\n");
        }
    } else {
        if (!strncmp(q, "ask ", 4))
            q += 4;
        if (!*q) {
            error_reply(o, "empty question");
        } else {
            int nt = router_ntools(model), best[2];
            float *p = malloc((size_t)nt * sizeof *p);
            if (!p) {
                error_reply(o, "out of memory");
            } else {
                router_rank(model, q, p, best);
                const char *t1 = router_tool(model, best[0]), *t2 = best[1] >= 0 ? router_tool(model, best[1]) : "";
                sb_printf(o, "{\"question\":");
                sb_json(o, q);
                sb_printf(o, ",\"model\":\"%s\",\"tool\":\"%s\",\"p\":%.3f,\"second\":{\"tool\":\"%s\",\"p\":%.3f},",
                          model_name, t1, p[best[0]], t2, best[1] >= 0 ? p[best[1]] : 0.0);
                if (threshold > 0 && p[best[0]] < threshold) {
                    sb_printf(o, "\"clarify\":true,\"answer\":\"Do you mean %s or %s? Ask again with "
                                 "'call <tool> ...'.\",\"points\":[]}\n", t1, t2);
                } else {
                    refresh();
                    ask_answer(&site, t1, q, o);
                    sb_printf(o, "}\n");
                }
                free(p);
            }
        }
    }
    pthread_mutex_unlock(&lock);
    if (verbose)
        fprintf(stderr, "askd: %.80s -> %zu bytes\n", q, o->n);
}

/* ---- /dev/ask ---- */

static IOFUNC_OCB_T *ocb_calloc(resmgr_context_t *ctp, IOFUNC_ATTR_T *attr)
{
    (void)ctp;
    (void)attr;
    return calloc(1, sizeof(struct ask_ocb));
}

static void ocb_free(IOFUNC_OCB_T *ocb)
{
    free(ocb->reply);
    free(ocb);
}

static int io_write(resmgr_context_t *ctp, io_write_t *msg, struct ask_ocb *ocb)
{
    int status = iofunc_write_verify(ctp, msg, &ocb->hdr, NULL);
    if (status != EOK)
        return status;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
        return ENOSYS;
    size_t nbytes = _IO_WRITE_GET_NBYTES(msg);
    char req[MAX_REQ + 1];
    if (nbytes == 0 || nbytes > MAX_REQ)
        return EINVAL;
    if (resmgr_msgget(ctp, req, nbytes, sizeof(msg->i)) != (ssize_t)nbytes)
        return EIO;
    req[nbytes] = 0;
    struct sbuf o = {0};
    handle(req, &o);
    free(ocb->reply);
    ocb->reply = o.b;
    ocb->len = o.n;
    ocb->off = 0;
    _IO_SET_WRITE_NBYTES(ctp, nbytes);
    return _RESMGR_NPARTS(0);
}

static int io_read(resmgr_context_t *ctp, io_read_t *msg, struct ask_ocb *ocb)
{
    int status = iofunc_read_verify(ctp, msg, &ocb->hdr, NULL);
    if (status != EOK)
        return status;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
        return ENOSYS;
    size_t nbytes = ocb->len - ocb->off;
    if (nbytes > _IO_READ_GET_NBYTES(msg))
        nbytes = _IO_READ_GET_NBYTES(msg);
    if (nbytes) {
        MsgReply(ctp->rcvid, (long)nbytes, ocb->reply + ocb->off, nbytes);
        ocb->off += nbytes;
    } else {
        MsgReply(ctp->rcvid, 0, NULL, 0);
    }
    return _RESMGR_NOREPLY;
}

/* ---- TCP ---- */

static struct {
    uint32_t net, mask;
} allow[MAX_ALLOW];
static int nallow;

static int parse_allow(const char *list)
{
    char buf[256];
    snprintf(buf, sizeof buf, "%s", list);
    char *save = NULL;
    for (char *t = strtok_r(buf, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
        if (nallow == MAX_ALLOW)
            return -1;
        int len = 32;
        char *slash = strchr(t, '/');
        if (slash) {
            *slash = 0;
            len = atoi(slash + 1);
            if (len < 0 || len > 32)
                return -1;
        }
        struct in_addr a;
        if (inet_pton(AF_INET, t, &a) != 1)
            return -1;
        uint32_t mask = len ? 0xFFFFFFFFu << (32 - len) : 0;
        allow[nallow].mask = mask;
        allow[nallow].net = ntohl(a.s_addr) & mask;
        nallow++;
    }
    return nallow ? 0 : -1;
}

static int allowed(const struct sockaddr_in *peer)
{
    uint32_t a = ntohl(peer->sin_addr.s_addr);
    for (int k = 0; k < nallow; k++)
        if ((a & allow[k].mask) == allow[k].net)
            return 1;
    return 0;
}

static void *tcp_loop(void *arg)
{
    int ls = (int)(intptr_t)arg;
    for (;;) {
        struct sockaddr_in peer;
        socklen_t pl = sizeof peer;
        int s = accept(ls, (struct sockaddr *)&peer, &pl);
        if (s == -1) {
            if (errno != EINTR && errno != ECONNABORTED)
                sleep(1);
            continue;
        }
        if (pl < (socklen_t)sizeof peer || peer.sin_family != AF_INET || !allowed(&peer)) {
            if (verbose)
                fprintf(stderr, "askd: refused %s\n", inet_ntoa(peer.sin_addr));
            close(s);
            continue;
        }
        struct timeval tv = {5, 0};
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        char req[MAX_REQ + 1];
        size_t n = 0;
        int complete = 0;
        while (n < MAX_REQ) {
            ssize_t r = recv(s, req + n, MAX_REQ - n, 0);
            if (r <= 0)
                break;
            n += (size_t)r;
            if (memchr(req, '\n', n)) {
                complete = 1;
                break;
            }
        }
        req[n] = 0;
        struct sbuf o = {0};
        if (!complete && n == MAX_REQ)
            error_reply(&o, "request longer than 1024 bytes");
        else if (n == 0)
            error_reply(&o, "empty request");
        else {
            req[strcspn(req, "\n")] = 0;
            handle(req, &o);
        }
        for (size_t sent = 0; o.b && sent < o.n;) {
            ssize_t w = send(s, o.b + sent, o.n - sent, 0);
            if (w <= 0)
                break;
            sent += (size_t)w;
        }
        sb_free(&o);
        close(s);
    }
    return NULL;
}

static int start_tcp(const char *conns, const char *name)
{
    char port[16], list[256];
    if (ask_conn_get(conns, name, "port", port, sizeof port))
        return 0;                                   /* no TCP: /dev/ask only */
    if (ask_conn_get(conns, name, "allow", list, sizeof list) || parse_allow(list)) {
        fprintf(stderr, "askd: connection %s: allow=<a.b.c.d[/len]>,... (at most %d) is required\n", name,
                MAX_ALLOW);
        return -1;
    }
    int ls = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)atoi(port));
    sa.sin_addr.s_addr = htonl(INADDR_ANY);
    if (ls == -1 || setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) == -1 ||
        bind(ls, (struct sockaddr *)&sa, sizeof sa) == -1 || listen(ls, 4) == -1) {
        fprintf(stderr, "askd: tcp port %s: %s\n", port, strerror(errno));
        return -1;
    }
    pthread_t th;
    if (pthread_create(&th, NULL, tcp_loop, (void *)(intptr_t)ls) != EOK) {
        fprintf(stderr, "askd: thread: %s\n", strerror(errno));
        return -1;
    }
    fprintf(stderr, "askd: tcp port %s for %s\n", port, list);
    return 0;
}

int main(int argc, char **argv)
{
    const char *ask_conf = NULL, *points = NULL, *conns = NULL, *model_file = NULL, *conn = "ask";
    int opt;
    while ((opt = getopt(argc, argv, "a:c:k:m:n:t:v")) != -1) {
        switch (opt) {
        case 'a': ask_conf = optarg; break;
        case 'c': points = optarg; break;
        case 'k': conns = optarg; break;
        case 'm': model_file = optarg; break;
        case 'n': conn = optarg; break;
        case 't': threshold = atof(optarg); break;
        case 'v': verbose = 1; break;
        default: ask_conf = NULL; optind = argc; break;
        }
    }
    if (!ask_conf || !points || !conns || !model_file) {
        fprintf(stderr, "usage: askd -a ask.conf -c points.conf -k connections.conf -m model.qgr [-n ask] "
                        "[-t threshold] [-v]\n");
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);
    char err[256];
    if (ask_load(&site, ask_conf, points, err, sizeof err) || ask_load_priorities(&site, conns, err, sizeof err)) {
        fprintf(stderr, "askd: %s\n", err);
        return 1;
    }
    if (!(model = router_load(model_file, err, sizeof err))) {
        fprintf(stderr, "askd: %s\n", err);
        return 1;
    }
    for (int t = 0; t < ask_ntools; t++)
        if (router_tool_index(model, ask_tools[t]) < 0) {
            fprintf(stderr, "askd: the model has no tool %s\n", ask_tools[t]);
            return 1;
        }
    const char *base = strrchr(model_file, '/');
    snprintf(model_name, sizeof model_name, "%.*s", (int)strcspn(base ? base + 1 : model_file, "."),
             base ? base + 1 : model_file);

    dispatch_t *dpp = dispatch_create();
    if (!dpp) {
        perror("askd: dispatch_create");
        return 1;
    }
    static resmgr_connect_funcs_t connect_funcs;
    static resmgr_io_funcs_t io_funcs;
    static iofunc_funcs_t ocb_funcs = {.nfuncs = _IOFUNC_NFUNCS, .ocb_calloc = ocb_calloc, .ocb_free = ocb_free};
    static iofunc_mount_t mount = {.funcs = &ocb_funcs};
    static iofunc_attr_t attr;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs, _RESMGR_IO_NFUNCS, &io_funcs);
    io_funcs.read = io_read;
    io_funcs.write = io_write;
    iofunc_attr_init(&attr, S_IFCHR | 0666, NULL, NULL);
    attr.mount = &mount;
    resmgr_attr_t rattr;
    memset(&rattr, 0, sizeof rattr);
    rattr.nparts_max = 1;
    rattr.msg_max_size = MAX_REQ + 512;
    if (resmgr_attach(dpp, &rattr, ASK_PATH, _FTYPE_ANY, 0, &connect_funcs, &io_funcs, &attr) == -1) {
        fprintf(stderr, "askd: resmgr_attach %s: %s\n", ASK_PATH, strerror(errno));
        return 1;
    }
    if (start_tcp(conns, conn))
        return 1;
    fprintf(stderr, "askd: %d points, %d equipment, model %s (%d tools), serving " ASK_PATH "\n", site.npt,
            site.neq, model_name, router_ntools(model));
    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    for (;;) {
        if (!(ctp = dispatch_block(ctp))) {
            perror("askd: dispatch_block");
            return 1;
        }
        dispatch_handler(ctp);
    }
}
