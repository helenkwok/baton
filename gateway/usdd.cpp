/*
 * usdd - the plant as a live OpenUSD stage on the gateway.
 *
 *   usdd -s plant.usda -k connections.conf [-n usd] [-i ms] [-r /dev/bms] [-v]
 *
 * Opens the plant layer that pointgen writes (tools/pointgen/usdgen.py), finds every point attribute (customData
 * "path"), and every -i milliseconds (default 2000) reads those points from /dev/bms and writes value, quality, time
 * and each prim's status and colour into the stage's session layer, an in-memory layer stronger than the plant
 * layer. The plant layer on disk is never changed.
 *
 * Read-only: points are opened O_RDONLY and only read(); run it as a user outside bmsd's writers group
 * (slm-gateway.xml). HTTP, read-only: connection <n> (default "usd") gives port=<port> allow=<a.b.c.d[/len]>,...;
 * other peers are disconnected unanswered.
 *   GET /plant.usda    the composed stage, flattened (geometry, point metadata and the latest values)
 *   GET /live.usda     the session layer alone (what usdd authored)
 *   GET /view.usda     the flattened stage without the point attributes, for viewers (geometry and colours)
 *   GET /values.json   the same values read back from the stage, by prim path
 *
 * Status colours: ok green, stale amber, a point in comm-failure / out-of-range / invalid red-orange, an alarm
 * (customData alarmIf: "true", "false" or ">N") red, no data yet grey.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <pxr/pxr.h>
#include <pxr/base/gf/vec3f.h>
#include <pxr/base/vt/array.h>
#include <pxr/usd/sdf/layer.h>
#include <pxr/usd/sdf/primSpec.h>
#include <pxr/usd/sdf/propertySpec.h>
#include <pxr/usd/usd/attribute.h>
#include <pxr/usd/usd/prim.h>
#include <pxr/usd/usd/primRange.h>
#include <pxr/usd/usd/stage.h>
#include <pxr/usd/usdGeom/gprim.h>

#include <arpa/inet.h>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <sys/time.h>
#include <thread>
#include <unistd.h>
#include <vector>

PXR_NAMESPACE_USING_DIRECTIVE

namespace {

bool verbose = false;

struct Point {
    std::string path, alarmIf;
    bool isBool = false;
    UsdAttribute value, quality, time;
    size_t owner = 0;                       // index into owners
    // latest reading
    std::string q = "uninitialized", t;
    double v = 0;
    bool hasValue = false;
};

struct Owner {
    UsdPrim prim;
    UsdAttribute status, color;             // qnxgw:status, body's primvars:displayColor
};

std::vector<Point> points;
std::vector<Owner> owners;
std::string pointRoot = "/dev/bms";

std::mutex outMutex;                        // guards the replies
std::string outPlant, outLive, outView, outValues;

/* ---- reading /dev/bms ---- */

/* one line as /dev/bms read() prints it: "<value> <units> <quality> <time> [cmd=<v>@<p>]" */
bool ReadPoint(Point &p)
{
    std::string file = pointRoot + "/" + p.path;
    int fd = open(file.c_str(), O_RDONLY);
    if (fd == -1)
        return false;
    char line[256];
    ssize_t n = read(fd, line, sizeof line - 1);
    close(fd);
    if (n <= 0)
        return false;
    line[n] = 0;
    char v[64], u[48], q[24], t[40];
    if (sscanf(line, "%63s %47s %23s %39s", v, u, q, t) != 4)
        return false;
    p.q = q;
    p.t = strcmp(t, "-") ? t : "";
    if (!strcmp(v, "-")) {
        p.hasValue = false;
    } else if (!strcmp(v, "true") || !strcmp(v, "false")) {
        p.v = !strcmp(v, "true");
        p.hasValue = true;
    } else {
        char *end = nullptr;
        p.v = strtod(v, &end);
        p.hasValue = end && *end == 0;
    }
    return true;
}

bool AlarmOn(const Point &p)
{
    if (p.alarmIf.empty() || p.q != "ok" || !p.hasValue)
        return false;
    if (p.alarmIf == "true")
        return p.v != 0;
    if (p.alarmIf == "false")
        return p.v == 0;
    if (p.alarmIf[0] == '>')
        return p.v > atof(p.alarmIf.c_str() + 1);
    return false;
}

/* worst first: alarm, fault, stale, no-data, ok */
const char *StatusOf(size_t owner)
{
    bool any = false, anyData = false, stale = false, fault = false, alarm = false;
    for (const Point &p : points) {
        if (p.owner != owner)
            continue;
        any = true;
        if (p.q == "uninitialized")
            continue;
        anyData = true;
        if (AlarmOn(p))
            alarm = true;
        else if (p.q == "stale")
            stale = true;
        else if (p.q != "ok")
            fault = true;
    }
    if (!any)
        return nullptr;
    return alarm ? "alarm" : fault ? "fault" : stale ? "stale" : anyData ? "ok" : "no-data";
}

GfVec3f ColourOf(const std::string &s)
{
    if (s == "ok") return GfVec3f(0.30f, 0.69f, 0.31f);
    if (s == "stale") return GfVec3f(1.00f, 0.70f, 0.00f);
    if (s == "fault") return GfVec3f(0.95f, 0.45f, 0.10f);
    if (s == "alarm") return GfVec3f(0.90f, 0.15f, 0.15f);
    return GfVec3f(0.62f, 0.62f, 0.62f);
}

std::string JsonString(const std::string &s)
{
    std::string o = "\"";
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') {
            o += '\\';
            o += (char)c;
        } else if (c < 0x20) {
            char b[8];
            snprintf(b, sizeof b, "\\u%04x", c);
            o += b;
        } else {
            o += (char)c;
        }
    }
    return o + "\"";
}

/* the values as the stage now holds them (read back through the composed stage, not from Point) */
std::string ValuesJson(const UsdStageRefPtr &stage)
{
    std::map<std::string, std::vector<size_t>> byPrim;
    for (size_t i = 0; i < points.size(); i++)
        byPrim[owners[points[i].owner].prim.GetPath().GetString()].push_back(i);
    std::string o = "{";
    bool firstPrim = true;
    for (auto &[primPath, idx] : byPrim) {
        UsdPrim prim = stage->GetPrimAtPath(SdfPath(primPath));
        TfToken status;
        prim.GetAttribute(TfToken("qnxgw:status")).Get(&status);
        VtValue name = prim.GetCustomDataByKey(TfToken("displayName"));
        o += std::string(firstPrim ? "" : ",") + JsonString(primPath) + ":{\"display\":" +
             JsonString(name.IsHolding<std::string>() ? name.UncheckedGet<std::string>() : "") +
             ",\"status\":" + JsonString(status.GetString()) + ",\"points\":{";
        firstPrim = false;
        bool firstPt = true;
        for (size_t i : idx) {
            const Point &p = points[i];
            TfToken q;
            std::string t;
            p.quality.Get(&q);
            p.time.Get(&t);
            std::string v = "null";
            if (p.isBool) {
                bool b;
                if (p.value.Get(&b))
                    v = b ? "true" : "false";
            } else {
                double d;
                if (p.value.Get(&d)) {
                    char b[32];
                    snprintf(b, sizeof b, "%.10g", d);
                    v = b;
                }
            }
            VtValue units = p.value.GetCustomDataByKey(TfToken("units"));
            VtValue disp = p.value.GetCustomDataByKey(TfToken("displayName"));
            o += std::string(firstPt ? "" : ",") + JsonString(p.path) + ":{\"value\":" + v +
                 ",\"units\":" + JsonString(units.IsHolding<std::string>() ? units.UncheckedGet<std::string>() : "") +
                 ",\"display\":" + JsonString(disp.IsHolding<std::string>() ? disp.UncheckedGet<std::string>() : "") +
                 ",\"quality\":" + JsonString(q.GetString()) + ",\"time\":" + JsonString(t) + "}";
            firstPt = false;
        }
        o += "}}";
    }
    return o + "}";
}

void Refresh(const UsdStageRefPtr &stage)
{
    int ok = 0;
    for (Point &p : points)
        if (ReadPoint(p))
            ok++;
    {
        SdfChangeBlock block;               // one round of notices for the whole update
        for (Point &p : points) {
            if (p.hasValue) {
                if (p.isBool)
                    p.value.Set(p.v != 0);
                else
                    p.value.Set(p.v);
            } else {
                p.value.Clear();
            }
            p.quality.Set(TfToken(p.q));
            p.time.Set(p.t);
        }
        for (size_t i = 0; i < owners.size(); i++) {
            const char *s = StatusOf(i);
            if (!s)
                continue;
            owners[i].status.Set(TfToken(s));
            if (owners[i].color)
                owners[i].color.Set(VtVec3fArray{ColourOf(s)});
        }
    }
    std::string plant, live, view;
    stage->ExportToString(&plant, /*addSourceFileComment=*/false);
    stage->GetSessionLayer()->ExportToString(&live);
    // for viewers: the same flattened stage without the point attributes (geometry and colours only); their
    // values are in values.json. three.js 0.187's USDA reader cannot read a namespaced attribute whose metadata
    // block spans lines.
    SdfLayerRefPtr flat = stage->Flatten(/*addSourceFileComment=*/false);
    std::vector<SdfPath> drop;
    flat->Traverse(SdfPath::AbsoluteRootPath(), [&drop](const SdfPath &p) {
        if (p.IsPropertyPath() && p.GetName().rfind("qnxgw:", 0) == 0)
            drop.push_back(p);
    });
    for (const SdfPath &p : drop) {
        SdfPrimSpecHandle prim = flat->GetPrimAtPath(p.GetPrimPath());
        if (prim)
            prim->RemoveProperty(flat->GetPropertyAtPath(p));
    }
    flat->ExportToString(&view);
    std::string values = ValuesJson(stage);
    std::lock_guard<std::mutex> lock(outMutex);
    outPlant.swap(plant);
    outLive.swap(live);
    outView.swap(view);
    outValues.swap(values);
    if (verbose)
        fprintf(stderr, "usdd: %d of %zu points read\n", ok, points.size());
}

bool Collect(const UsdStageRefPtr &stage)
{
    std::map<SdfPath, size_t> ownerOf;
    for (UsdPrim prim : stage->Traverse()) {
        for (const UsdAttribute &a : prim.GetAuthoredAttributes()) {
            const std::string name = a.GetName().GetString();
            if (name.rfind("qnxgw:", 0) != 0 || name.find(':', 6) != std::string::npos)
                continue;
            VtValue path = a.GetCustomDataByKey(TfToken("path"));
            if (!path.IsHolding<std::string>())
                continue;
            Point p;
            p.path = path.UncheckedGet<std::string>();
            VtValue al = a.GetCustomDataByKey(TfToken("alarmIf"));
            if (al.IsHolding<std::string>())
                p.alarmIf = al.UncheckedGet<std::string>();
            p.isBool = a.GetTypeName() == SdfValueTypeNames->Bool;
            p.value = a;
            p.quality = prim.GetAttribute(TfToken(name + ":quality"));
            p.time = prim.GetAttribute(TfToken(name + ":time"));
            if (!p.quality || !p.time) {
                fprintf(stderr, "usdd: %s: no %s:quality / :time attributes\n", prim.GetPath().GetText(),
                        name.c_str());
                return false;
            }
            auto it = ownerOf.find(prim.GetPath());
            if (it == ownerOf.end()) {
                Owner o;
                o.prim = prim;
                o.status = prim.GetAttribute(TfToken("qnxgw:status"));
                UsdGeomGprim body(prim.GetChild(TfToken("body")));
                if (body)
                    o.color = body.GetDisplayColorAttr();
                it = ownerOf.emplace(prim.GetPath(), owners.size()).first;
                owners.push_back(o);
            }
            p.owner = it->second;
            points.push_back(p);
        }
    }
    return !points.empty();
}

/* ---- HTTP, read-only ---- */

constexpr int MAX_ALLOW = 8;
struct Net {
    uint32_t net, mask;
};
std::vector<Net> allow;

/* "key=value key=value" of connection <name> in connections.conf (tab after the name) */
bool ConnGet(const char *file, const char *name, const char *key, std::string *out)
{
    FILE *f = fopen(file, "r");
    if (!f)
        return false;
    char line[1024];
    bool found = false;
    size_t ln = strlen(name), lk = strlen(key);
    while (!found && fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (strncmp(line, name, ln) || line[ln] != '\t')
            continue;
        for (char *kv = line + ln + 1; *kv;) {
            size_t l = strcspn(kv, " ");
            if (l > lk && !strncmp(kv, key, lk) && kv[lk] == '=') {
                out->assign(kv + lk + 1, l - lk - 1);
                found = true;
                break;
            }
            kv += l + (kv[l] ? 1 : 0);
        }
    }
    fclose(f);
    return found;
}

bool ParseAllow(const std::string &list)
{
    size_t start = 0;
    while (start <= list.size()) {
        size_t comma = list.find(',', start);
        std::string t = list.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
        start = comma == std::string::npos ? list.size() + 1 : comma + 1;
        if (t.empty())
            continue;
        int len = 32;
        size_t slash = t.find('/');
        if (slash != std::string::npos) {
            len = atoi(t.c_str() + slash + 1);
            t.resize(slash);
            if (len < 0 || len > 32)
                return false;
        }
        in_addr a;
        if (inet_pton(AF_INET, t.c_str(), &a) != 1 || (int)allow.size() == MAX_ALLOW)
            return false;
        uint32_t mask = len ? 0xFFFFFFFFu << (32 - len) : 0;
        allow.push_back({ntohl(a.s_addr) & mask, mask});
    }
    return !allow.empty();
}

bool Allowed(const sockaddr_in &peer)
{
    uint32_t a = ntohl(peer.sin_addr.s_addr);
    for (const Net &n : allow)
        if ((a & n.mask) == n.net)
            return true;
    return false;
}

void Reply(int s, const char *status, const char *type, const std::string &body)
{
    char head[256];
    int n = snprintf(head, sizeof head,
                     "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nCache-Control: no-store\r\n"
                     "Connection: close\r\n\r\n", status, type, body.size());
    std::string all(head, n);
    all += body;
    for (size_t sent = 0; sent < all.size();) {
        ssize_t w = send(s, all.data() + sent, all.size() - sent, 0);
        if (w <= 0)
            break;
        sent += (size_t)w;
    }
}

void Serve(int s)
{
    timeval tv = {5, 0};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    char req[4096];
    size_t n = 0;
    while (n < sizeof req - 1) {
        ssize_t r = recv(s, req + n, sizeof req - 1 - n, 0);
        if (r <= 0)
            break;
        n += (size_t)r;
        req[n] = 0;
        if (strstr(req, "\r\n\r\n") || strstr(req, "\n\n"))
            break;
    }
    req[n] = 0;
    char method[8] = "", target[128] = "";
    if (sscanf(req, "%7s %127s", method, target) != 2) {
        Reply(s, "400 Bad Request", "text/plain", "bad request\n");
        return;
    }
    if (strcmp(method, "GET") && strcmp(method, "HEAD")) {
        Reply(s, "405 Method Not Allowed", "text/plain", "read-only: GET only\n");
        return;
    }
    std::string path = target;
    path = path.substr(0, path.find('?'));
    std::string body;
    const char *type = "text/plain; charset=utf-8";
    {
        std::lock_guard<std::mutex> lock(outMutex);
        if (path == "/plant.usda")
            body = outPlant;
        else if (path == "/live.usda")
            body = outLive;
        else if (path == "/view.usda")
            body = outView;
        else if (path == "/values.json") {
            body = outValues;
            type = "application/json";
        } else if (path == "/") {
            body = "usdd: GET /plant.usda, /live.usda, /view.usda, /values.json\n";
        } else {
            Reply(s, "404 Not Found", "text/plain", "not found\n");
            return;
        }
    }
    if (!strcmp(method, "HEAD")) {
        Reply(s, "200 OK", type, "");
        return;
    }
    Reply(s, "200 OK", type, body);
}

void HttpLoop(int ls)
{
    for (;;) {
        sockaddr_in peer;
        socklen_t pl = sizeof peer;
        int s = accept(ls, (sockaddr *)&peer, &pl);
        if (s == -1) {
            if (errno != EINTR && errno != ECONNABORTED)
                sleep(1);
            continue;
        }
        if (pl < (socklen_t)sizeof peer || peer.sin_family != AF_INET || !Allowed(peer)) {
            if (verbose)
                fprintf(stderr, "usdd: refused %s\n", inet_ntoa(peer.sin_addr));
            close(s);
            continue;
        }
        Serve(s);
        close(s);
    }
}

bool StartHttp(const char *conns, const char *name)
{
    std::string port, list;
    if (!ConnGet(conns, name, "port", &port)) {
        fprintf(stderr, "usdd: connection %s: port=<port> is required\n", name);
        return false;
    }
    if (!ConnGet(conns, name, "allow", &list) || !ParseAllow(list)) {
        fprintf(stderr, "usdd: connection %s: allow=<a.b.c.d[/len]>,... (at most %d) is required\n", name,
                MAX_ALLOW);
        return false;
    }
    int ls = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)atoi(port.c_str()));
    sa.sin_addr.s_addr = htonl(INADDR_ANY);
    if (ls == -1 || setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) == -1 ||
        bind(ls, (sockaddr *)&sa, sizeof sa) == -1 || listen(ls, 4) == -1) {
        fprintf(stderr, "usdd: http port %s: %s\n", port.c_str(), strerror(errno));
        return false;
    }
    std::thread(HttpLoop, ls).detach();
    fprintf(stderr, "usdd: http port %s for %s\n", port.c_str(), list.c_str());
    return true;
}

} // namespace

int main(int argc, char **argv)
{
    const char *layer = nullptr, *conns = nullptr, *conn = "usd";
    long interval = 2000;
    int opt;
    while ((opt = getopt(argc, argv, "s:k:n:i:r:v")) != -1) {
        switch (opt) {
        case 's': layer = optarg; break;
        case 'k': conns = optarg; break;
        case 'n': conn = optarg; break;
        case 'i': interval = atol(optarg); break;
        case 'r': pointRoot = optarg; break;
        case 'v': verbose = true; break;
        default: layer = nullptr; conns = nullptr; break;
        }
    }
    if (!layer || !conns || interval < 200) {
        fprintf(stderr, "usage: usdd -s plant.usda -k connections.conf [-n usd] [-i ms >= 200] [-r /dev/bms] [-v]\n");
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);
    UsdStageRefPtr stage = UsdStage::Open(layer);
    if (!stage) {
        fprintf(stderr, "usdd: cannot open %s\n", layer);
        return 1;
    }
    stage->SetEditTarget(stage->GetSessionLayer());
    if (!Collect(stage)) {
        fprintf(stderr, "usdd: %s has no point attributes (qnxgw:<name> with customData path)\n", layer);
        return 1;
    }
    fprintf(stderr, "usdd: %zu points on %zu prims from %s\n", points.size(), owners.size(), layer);
    Refresh(stage);
    if (!StartHttp(conns, conn))
        return 1;
    for (;;) {
        usleep((useconds_t)interval * 1000);
        Refresh(stage);
    }
}
