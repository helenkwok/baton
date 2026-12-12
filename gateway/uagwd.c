/*
 * uagwd - the gateway's OPC UA server: every /dev/bms point as an object of the OPC UA for BACnet model
 * (OPC 30030, BACnet_V2), built on open62541.
 *
 * The address space mirrors the gateway's BACnet device (bacgwd): Objects -> device (BACnetDeviceType)
 * -> "site" (BACnetStructuredViewType) -> one structured view per equipment -> one object per point
 * (BACnetAnalogInputType, BACnetAnalogValueType, BACnetBinaryInputType, BACnetBinaryValueType), with the
 * same BACnet object identifiers. Node IDs are strings in the namespace urn:qnx-hackathon:gateway:
 * "device", "sv/<equipment>", and the /dev/bms path for points (for example "ahu-1/supply-air-temp"); their
 * properties add "/<browse name>" ("ahu-1/supply-air-temp/Present_Value"), so node ids survive restarts.
 *
 * Every 500 ms each Present_Value is refreshed from bmsd (DCMD_BMS_READ) with bmsd's time stamp as the
 * source time stamp. The gateway's quality becomes the OPC UA status code (stale or communication failure:
 * UncertainLastUsableValue, out of range: UncertainEngineeringUnitsExceeded, invalid: Bad, no value yet:
 * BadWaitingForInitialData) and the fault bit of Status_Flags. Every message to bmsd has a kernel timeout
 * (TimerTimeout), so a bmsd that stops answering cannot block the OPC UA side.
 *
 * Commandable points (analog-value, binary-value) can be written:
 *   - Present_Value: a command at the write priority (-w, default 8 "Manual Operator" as OPC 30030 Annex B.5
 *     suggests; KBOB and AMEV also put a user's manual command from an operator station at 8);
 *   - one element of Priority_Array (IndexRange "i", i = priority - 1): a command at that priority, or a
 *     relinquish when the BACnetPriorityValue has no value (the NULL of OPC 30030 10.6.8).
 * Each write goes to /dev/bms as "<value>@<priority>" or "null@<priority>", so bmsd's permission, range and
 * priority rules decide, exactly as for a BACnet WriteProperty to bacgwd. Priority_Array mirrors bmsd's.
 *
 * Security: anyone may read, over any endpoint (also SecurityPolicy None). Writing needs a user login
 * (user name and password, accounts in <secret>/opcua-<user>.pw) on a SignAndEncrypt secure channel;
 * every other session is read-only. The server certificate and key are made on first start (self-signed,
 * RSA 2048) and kept in the PKI folder (OPC UA Part 12 F.1 layout): own/certs/cert.der,
 * own/private/key.der, trusted/certs/<name>.der. A client certificate that is not trusted is refused and saved
 * in rejected/certs/; moving it to trusted/certs/ and restarting uagwd accepts it.
 *
 * usage: uagwd -b bacnet-objects.conf -k connections.conf [-p port] [-w priority] [-P pki-dir]
 *              [-U secret-dir] [-v]
 *   device instance and name come from the "bacnet-server" entry of connections.conf; port 4840 by default
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <sys/neutrino.h>
#include <sys/stat.h>
#include <sys/slog2.h>
#include <stdarg.h>
#include <devctl.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <open62541/plugin/accesscontrol_default.h>
#include <open62541/plugin/certificategroup_default.h>
#include <open62541/plugin/create_certificate.h>
#include <open62541/plugin/log_stdout.h>
#include <open62541/server.h>
#include <open62541/server_config_default.h>
#include <open62541/nodeids_bacnet.h>
#include <open62541/types_bacnet_generated.h>

#include "bms.h"

#define MAX_POINTS 256
#define MAX_VIEWS 64
#define MAX_USERS 16
#define MAX_TRUSTED 64

#define POLL_TIMEOUT_MS 100
#define WRITE_TIMEOUT_MS 1000
#define GW_HOME "/data/home/qnxuser/gw"
#define BACNET_URI "http://opcfoundation.org/UA/BACnet_V2/"
#define GW_URI "urn:qnx-hackathon:gateway"

/* BACnet object type numbers (ISO 16484-5 clause 21) for Object_Identifier */
enum { OT_AI = 0, OT_AV = 2, OT_BI = 3, OT_BV = 5, OT_DEVICE = 8, OT_SV = 29 };

struct point {
    int otype;              /* OT_AI ... */
    uint32_t instance;
    char path[96];
    char units[48];
    char desc[128];
    int is_bool;
    int commandable;
    int fd;                 /* DCMD_BMS_READ, DCMD_BMS_PA */
    int wfd;                /* commandable points: writes, one message to bmsd each */
    UA_NodeId pv;           /* Present_Value variable */
    UA_NodeId flags;        /* Status_Flags variable */
    UA_NodeId pa;           /* Priority_Array variable (commandable points) */
    UA_DataValue cur;       /* Present_Value as last read from bmsd */
    struct bms_priority_array pav;
};

static struct point pts[MAX_POINTS];
static int npts;
static char views[MAX_VIEWS][96];
static int nviews;
static int verbose;
static int bmsd_silent;
static unsigned write_prio = 8; /* OPC 30030 Annex B.5: configurable, default 8 "Manual Operator" */
static UA_UInt16 ns_bac, ns_gw;

/* session attribute holding the user name of a session that may write (user login over SignAndEncrypt) */
#define WRITER_KEY UA_QUALIFIEDNAME(1, "uagwdWriter")

/* who logged in and wrote what: slog2 buffer "uagwd" (bmsd's own log has the write with uagwd's pid) */
static slog2_buffer_t logbuf;
static int have_slog;

static void audit(int severity, const char *fmt, ...)
{
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (have_slog)
        slog2c(logbuf, 0, (uint8_t)severity, line);
    fprintf(stderr, "uagwd: %s\n", line);
}

static void audit_open(void)
{
    slog2_buffer_set_config_t cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.num_buffers = 1;
    cfg.buffer_set_name = "uagwd";
    cfg.verbosity_level = SLOG2_INFO;
    cfg.buffer_config[0].buffer_name = "uagwd";
    cfg.buffer_config[0].num_pages = 4;
    have_slog = slog2_register(&cfg, &logbuf, 0) == 0;
}

static void bms_deadline(unsigned ms)
{
    uint64_t ns = (uint64_t)ms * 1000000u;
    TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, NULL, &ns, NULL);
}

/* ---------- configuration (the same files bacgwd reads) ---------- */

static int load_points(const char *file)
{
    FILE *f = fopen(file, "r");
    if (!f) {
        fprintf(stderr, "uagwd: %s: %s\n", file, strerror(errno));
        return -1;
    }
    char line[512];
    while (fgets(line, sizeof line, f) && npts < MAX_POINTS) {
        if (line[0] == '#')
            continue;
        char *col[6], *save, *tok = strtok_r(line, "\t\n", &save);
        int n = 0;
        while (tok && n < 6) {
            col[n++] = tok;
            tok = strtok_r(NULL, "\t\n", &save);
        }
        if (n < 5)
            continue;
        struct point *p = &pts[npts];
        memset(p, 0, sizeof *p);
        if (!strcmp(col[0], "analog-input")) p->otype = OT_AI;
        else if (!strcmp(col[0], "analog-value")) p->otype = OT_AV;
        else if (!strcmp(col[0], "binary-input")) { p->otype = OT_BI; p->is_bool = 1; }
        else if (!strcmp(col[0], "binary-value")) { p->otype = OT_BV; p->is_bool = 1; }
        else {
            fprintf(stderr, "uagwd: %s: object type %s not served\n", col[2], col[0]);
            continue;
        }
        p->instance = (uint32_t)strtoul(col[1], NULL, 10);
        snprintf(p->path, sizeof p->path, "%s", col[2]);
        snprintf(p->units, sizeof p->units, "%s", col[3]);
        snprintf(p->desc, sizeof p->desc, "%s", n > 5 ? col[5] : col[2]);
        p->commandable = (p->otype == OT_AV || p->otype == OT_BV) && !strcmp(col[4], "yes");
        p->wfd = -1;
        char dev[160];
        snprintf(dev, sizeof dev, "%s/%s", BMS_PREFIX, p->path);
        if ((p->fd = open(dev, O_RDONLY)) == -1 || (p->commandable && (p->wfd = open(dev, O_WRONLY)) == -1)) {
            fprintf(stderr, "uagwd: %s: %s (is bmsd running?)\n", dev, strerror(errno));
            fclose(f);
            return -1;
        }
        npts++;
    }
    fclose(f);
    return npts;
}

static void load_server(const char *file, uint32_t *instance, char *name, size_t nl)
{
    FILE *f = fopen(file, "r");
    if (!f)
        return;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        char *tab = strchr(line, '\t');
        if (line[0] == '#' || !tab)
            continue;
        *tab = '\0';
        if (strcmp(line, "bacnet-server"))
            continue;
        char *save, *kv = strtok_r(tab + 1, " \n", &save);
        for (; kv; kv = strtok_r(NULL, " \n", &save)) {
            if (!strncmp(kv, "device-instance=", 16)) *instance = (uint32_t)strtoul(kv + 16, NULL, 10);
            else if (!strncmp(kv, "name=", 5)) snprintf(name, nl, "%s", kv + 5);
        }
    }
    fclose(f);
}

/* BACnet engineering unit name -> UNECE Recommendation 20 code (OPC UA EUInformation) */
static const char *unece(const char *units)
{
    static const struct { const char *bacnet, *code; } map[] = {
        { "degrees-celsius", "CEL" }, { "percent", "P1" }, { "percent-relative-humidity", "P1" },
        { "kilowatts", "KWT" }, { "kilowatt-hours", "KWH" }, { "volts", "VLT" }, { "amperes", "AMP" },
        { "hertz", "HTZ" }, { "kilopascals", "KPA" }, { "cubic-meters", "MTQ" },
        { "cubic-meters-per-hour", "MQH" }, { "watts-per-square-meter", "D54" }, { "megawatts", "MAW" },
        { "micrograms-per-cubic-meter", "GQ" }, { "minutes", "MIN" }, { "hours", "HUR" },
    };
    for (size_t i = 0; i < sizeof map / sizeof map[0]; i++)
        if (!strcmp(units, map[i].bacnet))
            return map[i].code;
    return NULL;
}

/* ---------- address space ---------- */

static UA_NodeId child(UA_Server *s, UA_NodeId parent, const char *name)
{
    UA_QualifiedName qn = UA_QUALIFIEDNAME(ns_bac, (char *)(uintptr_t)name);
    UA_BrowsePathResult r = UA_Server_browseSimplifiedBrowsePath(s, parent, 1, &qn);
    UA_NodeId id = UA_NODEID_NULL;
    if (r.statusCode == UA_STATUSCODE_GOOD && r.targetsSize > 0)
        UA_NodeId_copy(&r.targets[0].targetId.nodeId, &id);
    UA_BrowsePathResult_clear(&r);
    return id;
}

static void set_child(UA_Server *s, UA_NodeId parent, const char *name, const void *value, const UA_DataType *type)
{
    UA_NodeId id = child(s, parent, name);
    if (UA_NodeId_isNull(&id))
        return;
    UA_Variant v;
    UA_Variant_setScalar(&v, (void *)(uintptr_t)value, type);
    UA_StatusCode rc = UA_Server_writeValue(s, id, v);
    if (rc != UA_STATUSCODE_GOOD && verbose)
        fprintf(stderr, "uagwd: %s: %s\n", name, UA_StatusCode_name(rc));
    UA_NodeId_clear(&id);
}

static UA_StatusCode add_object(UA_Server *s, const char *id, const char *name, const char *desc, UA_NodeId parent,
                                UA_NodeId type, int otype, uint32_t instance, UA_NodeId *out)
{
    UA_ObjectAttributes a = UA_ObjectAttributes_default;
    a.displayName = UA_LOCALIZEDTEXT("", (char *)(uintptr_t)name);
    a.description = UA_LOCALIZEDTEXT("en", (char *)(uintptr_t)desc);
    UA_StatusCode rc = UA_Server_addObjectNode(
        s, UA_NODEID_STRING(ns_gw, (char *)(uintptr_t)id), parent, UA_NS0ID(ORGANIZES),
        UA_QUALIFIEDNAME(ns_gw, (char *)(uintptr_t)name), type, a, NULL, out);
    if (rc != UA_STATUSCODE_GOOD) {
        fprintf(stderr, "uagwd: add %s: %s\n", id, UA_StatusCode_name(rc));
        return rc;
    }
    UA_UInt32 oid = ((UA_UInt32)otype << 22) | (instance & 0x3fffffu);
    set_child(s, *out, "Object_Identifier", &oid, &UA_TYPES[UA_TYPES_UINT32]);
    UA_Boolean oos = false;
    set_child(s, *out, "Out_Of_Service", &oos, &UA_TYPES[UA_TYPES_BOOLEAN]);
    return UA_STATUSCODE_GOOD;
}

/* ---------- Present_Value and Priority_Array: values from bmsd, writes to bmsd ---------- */

/* The user name of a session that may write (attribute set in activate()), copied into user[]; NULL if the
 * session may not write. The attribute lives and dies with the session, so there is no table to fill up. */
static const char *writer_of(UA_Server *s, const UA_NodeId *sid, char *user, size_t n)
{
    UA_String name;
    if (UA_Server_getSessionAttribute_scalar(s, sid, WRITER_KEY, &UA_TYPES[UA_TYPES_STRING], &name) !=
            UA_STATUSCODE_GOOD || name.length == 0)
        return NULL;
    snprintf(user, n, "%.*s", (int)name.length, (const char *)name.data);
    return user;
}

static struct point *point_of(void *nctx)
{
    struct point *p = nctx;
    return p >= pts && p < pts + npts ? p : NULL;
}

static void refresh_pa(struct point *p)
{
    struct bms_priority_array pa;
    bms_deadline(POLL_TIMEOUT_MS);
    if (devctl(p->fd, DCMD_BMS_PA, &pa, sizeof pa, NULL) == EOK)
        p->pav = pa;
}

/* send "<value>@<priority>" or "null@<priority>" to bmsd; bmsd's answer becomes the OPC UA status */
static UA_StatusCode bms_command(struct point *p, const char *text_in, const char *user)
{
    char text[128];                     /* named for bmsd's priority array: "#opcua <user>" */
    snprintf(text, sizeof text, "%s#opcua %.32s", text_in, user);
    errno = 0;
    bms_deadline(WRITE_TIMEOUT_MS);
    int err = write(p->wfd, text, strlen(text)) == (ssize_t)strlen(text) ? 0 : errno ? errno : EIO;
    if (err) {
        audit(SLOG2_WARNING, "user %s: write %s %s refused: %s", user, p->path, text, strerror(err));
        return err == ETIMEDOUT ? UA_STATUSCODE_BADTIMEOUT
             : err == ERANGE ? UA_STATUSCODE_BADOUTOFRANGE
             : err == EACCES || err == EPERM ? UA_STATUSCODE_BADUSERACCESSDENIED
             : err == EINVAL ? UA_STATUSCODE_BADTYPEMISMATCH
             : UA_STATUSCODE_BADINTERNALERROR;
    }
    audit(SLOG2_INFO, "user %s: write %s %s", user, p->path, text);
    refresh_pa(p);
    return UA_STATUSCODE_GOOD;
}

/* a scalar value -> "<value>" text for bmsd; 0 if the type does not fit the point */
static int value_text(const struct point *p, const UA_Variant *v, char *out, size_t n)
{
    if (!UA_Variant_isScalar(v))
        return 0;
    if (p->is_bool && v->type == &UA_TYPES[UA_TYPES_BOOLEAN])
        snprintf(out, n, "%s", *(UA_Boolean *)v->data ? "true" : "false");
    else if (!p->is_bool && v->type == &UA_TYPES[UA_TYPES_FLOAT])
        snprintf(out, n, "%.9g", (double)*(UA_Float *)v->data);
    else if (!p->is_bool && v->type == &UA_TYPES[UA_TYPES_DOUBLE])
        snprintf(out, n, "%.17g", *(UA_Double *)v->data);
    else
        return 0;
    return 1;
}

static UA_StatusCode pv_read(UA_Server *s, const UA_NodeId *sid, void *sctx, const UA_NodeId *nid, void *nctx,
                             UA_Boolean with_ts, const UA_NumericRange *range, UA_DataValue *dv)
{
    (void)s; (void)sid; (void)sctx; (void)nid;
    struct point *p = point_of(nctx);
    if (!p)
        return UA_STATUSCODE_BADINTERNALERROR;
    if (range) {
        dv->hasStatus = true;
        dv->status = UA_STATUSCODE_BADINDEXRANGENODATA;
        return UA_STATUSCODE_GOOD;
    }
    UA_StatusCode rc = UA_DataValue_copy(&p->cur, dv);
    if (!with_ts)
        dv->hasSourceTimestamp = false;
    return rc;
}

static UA_StatusCode pv_write(UA_Server *s, const UA_NodeId *sid, void *sctx, const UA_NodeId *nid, void *nctx,
                              const UA_NumericRange *range, const UA_DataValue *dv)
{
    (void)s; (void)sctx; (void)nid;
    struct point *p = point_of(nctx);
    char ubuf[64];
    const char *user = writer_of(s, sid, ubuf, sizeof ubuf);
    if (!p || !p->commandable || !user)
        return UA_STATUSCODE_BADUSERACCESSDENIED;
    if (range)
        return UA_STATUSCODE_BADINDEXRANGEINVALID;
    char v[48], text[64];
    if (!dv->hasValue || !value_text(p, &dv->value, v, sizeof v))
        return UA_STATUSCODE_BADTYPEMISMATCH;
    snprintf(text, sizeof text, "%s@%u", v, write_prio);
    return bms_command(p, text, user);
}

static UA_StatusCode pa_read(UA_Server *s, const UA_NodeId *sid, void *sctx, const UA_NodeId *nid, void *nctx,
                             UA_Boolean with_ts, const UA_NumericRange *range, UA_DataValue *dv)
{
    (void)s; (void)sid; (void)sctx; (void)nid; (void)with_ts;
    struct point *p = point_of(nctx);
    if (!p)
        return UA_STATUSCODE_BADINTERNALERROR;
    UA_BACnetPriorityValue a[BMS_PRIORITIES];
    for (int i = 0; i < BMS_PRIORITIES; i++) {
        UA_BACnetPriorityValue_init(&a[i]);
        if (!(p->pav.set & (1u << i)))
            continue; /* no command at this priority: NULL (OPC 30030 10.6.8) */
        if (p->is_bool) {
            a[i].switchField = UA_BACNETPRIORITYVALUESWITCH_BOOLEAN;
            a[i].fields.boolean = p->pav.value[i] != 0;
        } else {
            a[i].switchField = UA_BACNETPRIORITYVALUESWITCH_REAL;
            a[i].fields.real = (UA_Float)p->pav.value[i];
        }
    }
    UA_Variant all;
    UA_Variant_setArray(&all, a, BMS_PRIORITIES, &UA_TYPES_BACNET[UA_TYPES_BACNET_BACNETPRIORITYVALUE]);
    UA_StatusCode rc = range ? UA_Variant_copyRange(&all, &dv->value, *range) : UA_Variant_copy(&all, &dv->value);
    if (rc != UA_STATUSCODE_GOOD) {
        dv->hasStatus = true;
        dv->status = rc;
        return UA_STATUSCODE_GOOD;
    }
    dv->hasValue = true;
    return UA_STATUSCODE_GOOD;
}

/* one element of Priority_Array, selected with an IndexRange: command or relinquish at that priority */
static UA_StatusCode pa_write(UA_Server *s, const UA_NodeId *sid, void *sctx, const UA_NodeId *nid, void *nctx,
                              const UA_NumericRange *range, const UA_DataValue *dv)
{
    (void)s; (void)sctx; (void)nid;
    struct point *p = point_of(nctx);
    char ubuf[64];
    const char *user = writer_of(s, sid, ubuf, sizeof ubuf);
    if (!p || !p->commandable || !user)
        return UA_STATUSCODE_BADUSERACCESSDENIED;
    if (!range || range->dimensionsSize != 1 || range->dimensions[0].min != range->dimensions[0].max ||
        range->dimensions[0].min >= BMS_PRIORITIES)
        return UA_STATUSCODE_BADINDEXRANGEINVALID; /* one priority per write */
    unsigned prio = range->dimensions[0].min + 1;
    if (prio == 6)
        return UA_STATUSCODE_BADNOTWRITABLE; /* reserved for minimum on/off times (ISO 16484-5 19.2) */
    const UA_Variant *v = &dv->value;
    if (!dv->hasValue || v->arrayLength != 1 || v->type != &UA_TYPES_BACNET[UA_TYPES_BACNET_BACNETPRIORITYVALUE])
        return UA_STATUSCODE_BADTYPEMISMATCH;
    const UA_BACnetPriorityValue *pv = v->data;
    char text[64];
    switch (pv->switchField) {
    case UA_BACNETPRIORITYVALUESWITCH_NONE:
        snprintf(text, sizeof text, "null@%u", prio);
        break;
    case UA_BACNETPRIORITYVALUESWITCH_REAL:
        if (p->is_bool)
            return UA_STATUSCODE_BADTYPEMISMATCH;
        snprintf(text, sizeof text, "%.9g@%u", (double)pv->fields.real, prio);
        break;
    case UA_BACNETPRIORITYVALUESWITCH_DOUBLE:
        if (p->is_bool)
            return UA_STATUSCODE_BADTYPEMISMATCH;
        snprintf(text, sizeof text, "%.17g@%u", pv->fields._double, prio);
        break;
    case UA_BACNETPRIORITYVALUESWITCH_BOOLEAN:
        if (!p->is_bool)
            return UA_STATUSCODE_BADTYPEMISMATCH;
        snprintf(text, sizeof text, "%s@%u", pv->fields.boolean ? "true" : "false", prio);
        break;
    default:
        return UA_STATUSCODE_BADTYPEMISMATCH;
    }
    return bms_command(p, text, user);
}

/* Priority_Array is optional on BACnetAnalogValueType and BACnetBinaryValueType: create it on the
 * commandable points only (their node id is the /dev/bms path) */
static UA_Boolean optional_child(UA_Server *s, const UA_NodeId *sid, void *sctx, const UA_NodeId *src,
                                 const UA_NodeId *parent, const UA_NodeId *ref)
{
    (void)s; (void)sid; (void)sctx; (void)ref;
    if (src->namespaceIndex != ns_bac || src->identifierType != UA_NODEIDTYPE_NUMERIC ||
        (src->identifier.numeric != UA_BACNETID_BACNETANALOGVALUETYPE_PRIORITY_ARRAY &&
         src->identifier.numeric != UA_BACNETID_BACNETBINARYVALUETYPE_PRIORITY_ARRAY) ||
        parent->namespaceIndex != ns_gw || parent->identifierType != UA_NODEIDTYPE_STRING)
        return false;
    for (int i = 0; i < npts; i++) {
        UA_String path = UA_STRING(pts[i].path);
        if (pts[i].commandable && UA_String_equal(&parent->identifier.string, &path))
            return true;
    }
    return false;
}

/* Stable node ids for the children the information model creates (Present_Value, Priority_Array,
 * Status_Flags, ...): "<parent id>/<browse name>", e.g. "ahu-1/supply-air-temp/Present_Value". Without this,
 * open62541 gives them random numeric ids, so clients that store node ids break after a restart. */
static UA_StatusCode child_id(UA_Server *s, const UA_NodeId *sid, void *sctx, const UA_NodeId *src,
                              const UA_NodeId *parent, const UA_NodeId *ref, UA_NodeId *out)
{
    (void)sid; (void)sctx; (void)ref;
    if (parent->namespaceIndex != ns_gw || parent->identifierType != UA_NODEIDTYPE_STRING)
        return UA_STATUSCODE_GOOD; /* keep the numeric id open62541 assigns */
    UA_QualifiedName bn;
    UA_QualifiedName_init(&bn);
    if (UA_Server_readBrowseName(s, *src, &bn) != UA_STATUSCODE_GOOD || bn.name.length == 0) {
        UA_QualifiedName_clear(&bn);
        return UA_STATUSCODE_GOOD;
    }
    char id[256];
    int n = snprintf(id, sizeof id, "%.*s/%.*s", (int)parent->identifier.string.length,
                     (const char *)parent->identifier.string.data, (int)bn.name.length, (const char *)bn.name.data);
    UA_QualifiedName_clear(&bn);
    if (n <= 0 || (size_t)n >= sizeof id)
        return UA_STATUSCODE_GOOD;
    UA_NodeId_clear(out);
    *out = UA_NODEID_STRING_ALLOC(ns_gw, id);
    return UA_STATUSCODE_GOOD;
}

/* BACnetStructuredViewType is abstract in OPC 30030; the gateway's views use a concrete subtype of it */
static UA_StatusCode add_view_type(UA_Server *s)
{
    UA_ObjectTypeAttributes a = UA_ObjectTypeAttributes_default;
    a.displayName = UA_LOCALIZEDTEXT("", "GatewayStructuredViewType");
    a.description = UA_LOCALIZEDTEXT("en", "Structured View of the gateway: the site or one equipment");
    a.isAbstract = false;
    return UA_Server_addObjectTypeNode(s, UA_NODEID_STRING(ns_gw, "GatewayStructuredViewType"),
                                       UA_NODEID_NUMERIC(ns_bac, UA_BACNETID_BACNETSTRUCTUREDVIEWTYPE),
                                       UA_NS0ID(HASSUBTYPE), UA_QUALIFIEDNAME(ns_gw, "GatewayStructuredViewType"), a,
                                       NULL, NULL);
}

static int build(UA_Server *s, uint32_t device, const char *name)
{
    UA_NodeId dev, site;
    UA_StatusCode trc = add_view_type(s);
    if (trc != UA_STATUSCODE_GOOD) {
        fprintf(stderr, "uagwd: add GatewayStructuredViewType: %s\n", UA_StatusCode_name(trc));
        return -1;
    }
    const UA_NodeId svtype = UA_NODEID_STRING(ns_gw, "GatewayStructuredViewType");
    if (add_object(s, "device", name, "QNX 8.0 building gateway: /dev/bms points over OPC UA",
                   UA_NS0ID(OBJECTSFOLDER), UA_NODEID_NUMERIC(ns_bac, UA_BACNETID_BACNETDEVICETYPE), OT_DEVICE,
                   device, &dev))
        return -1;
    UA_String model = UA_STRING("QNX 8.0 building gateway");
    set_child(s, dev, "Model_Name", &model, &UA_TYPES[UA_TYPES_STRING]);
    char sitedesc[128];
    snprintf(sitedesc, sizeof sitedesc, "All points of %s", name);
    if (add_object(s, "sv/site", "site", sitedesc, dev, svtype, OT_SV, 1, &site))
        return -1;

    UA_NodeId eqnode[MAX_VIEWS];
    for (int i = 0; i < npts; i++) {
        struct point *p = &pts[i];
        const char *slash = strrchr(p->path, '/');
        size_t len = slash ? (size_t)(slash - p->path) : 0;
        int v = 0;
        while (v < nviews && (strlen(views[v]) != len || strncmp(views[v], p->path, len)))
            v++;
        if (v == nviews) {
            if (nviews == MAX_VIEWS)
                return -1;
            snprintf(views[v], sizeof views[v], "%.*s", (int)len, p->path);
            char id[112], desc[128];
            snprintf(id, sizeof id, "sv/%s", views[v]);
            snprintf(desc, sizeof desc, "Points of %s", views[v]);
            /* instance numbers as in bacgwd: site is 1, equipment views follow in order */
            if (add_object(s, id, views[v], desc, site, svtype, OT_SV, (uint32_t)v + 2, &eqnode[v]))
                return -1;
            nviews++;
        }
        static const UA_UInt32 types[] = { [OT_AI] = UA_BACNETID_BACNETANALOGINPUTTYPE,
                                           [OT_AV] = UA_BACNETID_BACNETANALOGVALUETYPE,
                                           [OT_BI] = UA_BACNETID_BACNETBINARYINPUTTYPE,
                                           [OT_BV] = UA_BACNETID_BACNETBINARYVALUETYPE };
        UA_NodeId obj;
        if (add_object(s, p->path, p->path, p->desc, eqnode[v], UA_NODEID_NUMERIC(ns_bac, types[p->otype]),
                       p->otype, p->instance, &obj))
            return -1;
        p->pv = child(s, obj, "Present_Value");
        p->flags = child(s, obj, "Status_Flags");
        UA_DataValue_init(&p->cur);
        p->cur.hasStatus = true;
        p->cur.status = UA_STATUSCODE_BADWAITINGFORINITIALDATA;
        if (!UA_NodeId_isNull(&p->pv)) {
            UA_CallbackValueSource src = { .read = pv_read, .write = p->commandable ? pv_write : NULL };
            UA_Server_setNodeContext(s, p->pv, p);
            UA_Server_setVariableNode_callbackValueSource(s, p->pv, src);
            if (p->commandable)
                UA_Server_writeAccessLevel(s, p->pv, UA_ACCESSLEVELMASK_READ | UA_ACCESSLEVELMASK_WRITE);
        }
        if (p->commandable) {
            p->pa = child(s, obj, "Priority_Array");
            if (UA_NodeId_isNull(&p->pa)) {
                fprintf(stderr, "uagwd: %s: no Priority_Array\n", p->path);
            } else {
                UA_CallbackValueSource src = { .read = pa_read, .write = pa_write };
                UA_Server_setNodeContext(s, p->pa, p);
                UA_Server_setVariableNode_callbackValueSource(s, p->pa, src);
                UA_Server_writeAccessLevel(s, p->pa, UA_ACCESSLEVELMASK_READ | UA_ACCESSLEVELMASK_WRITE);
            }
        }
        const char *code = p->is_bool ? NULL : unece(p->units);
        UA_NodeId eu = UA_NODEID_NULL;
        if (code && !UA_NodeId_isNull(&p->pv)) {
            UA_QualifiedName qn = UA_QUALIFIEDNAME(0, "EngineeringUnits");
            UA_BrowsePathResult r = UA_Server_browseSimplifiedBrowsePath(s, p->pv, 1, &qn);
            if (r.statusCode == UA_STATUSCODE_GOOD && r.targetsSize > 0)
                UA_NodeId_copy(&r.targets[0].targetId.nodeId, &eu);
            UA_BrowsePathResult_clear(&r);
        }
        if (!UA_NodeId_isNull(&eu)) {
            UA_EUInformation info;
            UA_EUInformation_init(&info);
            info.namespaceUri = UA_STRING("http://www.opcfoundation.org/UA/units/un/cefact");
            info.unitId = 0;
            for (const char *c = code; *c; c++)
                info.unitId = (info.unitId << 8) | (UA_Int32)(unsigned char)*c;
            info.displayName = UA_LOCALIZEDTEXT("", (char *)(uintptr_t)p->units);
            UA_Variant v;
            UA_Variant_setScalar(&v, &info, &UA_TYPES[UA_TYPES_EUINFORMATION]);
            UA_Server_writeValue(s, eu, v);
            UA_NodeId_clear(&eu);
        }
        if (UA_NodeId_isNull(&p->pv))
            fprintf(stderr, "uagwd: %s: no Present_Value\n", p->path);
    }
    return 0;
}

/* ---------- values from bmsd ---------- */

static void write_flags(UA_Server *s, const struct point *p, int fault)
{
    if (UA_NodeId_isNull(&p->flags))
        return;
    /* BACnetStatusFlags bits: 0 in-alarm, 1 fault, 2 overridden, 3 out-of-service */
    UA_Byte bits = fault ? 0x02 : 0x00, valid = 0x0f;
    UA_BACnetStatusFlags f;
    f.value.length = 1;
    f.value.data = &bits;
    f.validBits.length = 1;
    f.validBits.data = &valid;
    UA_Variant v;
    UA_Variant_setScalar(&v, &f, &UA_TYPES_BACNET[UA_TYPES_BACNET_BACNETSTATUSFLAGS]);
    UA_Server_writeValue(s, p->flags, v);
}

static UA_StatusCode status_of(int q)
{
    switch (q) {
    case BMS_Q_OK: return UA_STATUSCODE_GOOD;
    case BMS_Q_STALE:
    case BMS_Q_COMM: return UA_STATUSCODE_UNCERTAINLASTUSABLEVALUE;
    case BMS_Q_RANGE: return UA_STATUSCODE_UNCERTAINENGINEERINGUNITSEXCEEDED;
    case BMS_Q_UNINIT: return UA_STATUSCODE_BADWAITINGFORINITIALDATA;
    default: return UA_STATUSCODE_BAD;
    }
}

static void sync_points(UA_Server *s, void *data)
{
    (void)data;
    for (int i = 0; i < npts; i++) {
        struct point *p = &pts[i];
        struct bms_value v;
        bms_deadline(POLL_TIMEOUT_MS);
        int rc = devctl(p->fd, DCMD_BMS_READ, &v, sizeof v, NULL);
        if (rc == ETIMEDOUT) {
            if (!bmsd_silent)
                fprintf(stderr, "uagwd: bmsd did not answer within %u ms; values marked uncertain\n",
                        POLL_TIMEOUT_MS);
            bmsd_silent = 1;
            for (int j = 0; j < npts; j++) {
                if (pts[j].cur.hasValue)
                    pts[j].cur.status = UA_STATUSCODE_UNCERTAINLASTUSABLEVALUE;
                write_flags(s, &pts[j], 1);
            }
            return;
        }
        if (rc != EOK || UA_NodeId_isNull(&p->pv))
            continue;
        if (bmsd_silent) {
            fprintf(stderr, "uagwd: bmsd answers again\n");
            bmsd_silent = 0;
        }
        /* Present_Value is a callback value source: reads (and subscriptions) get this cached value */
        UA_DataValue *dv = &p->cur;
        UA_DataValue_clear(dv);
        UA_Float f = (UA_Float)v.value;
        UA_Boolean b = v.value != 0;
        if (v.quality != BMS_Q_UNINIT) {
            if (p->is_bool)
                UA_Variant_setScalarCopy(&dv->value, &b, &UA_TYPES[UA_TYPES_BOOLEAN]);
            else
                UA_Variant_setScalarCopy(&dv->value, &f, &UA_TYPES[UA_TYPES_FLOAT]);
            dv->hasValue = true;
        }
        dv->hasStatus = true;
        dv->status = status_of(v.quality);
        if (v.ts_sec) {
            dv->hasSourceTimestamp = true;
            dv->sourceTimestamp = UA_DateTime_fromUnixTime(v.ts_sec) + (UA_DateTime)v.ts_nsec / 100;
        }
        if (p->commandable)
            refresh_pa(p);
        write_flags(s, p, v.quality != BMS_Q_OK && v.quality != BMS_Q_UNINIT);
    }
}

/* ---------- access control: read for everyone, write for logged-in users on encrypted channels ---------- */

static UA_StatusCode (*default_activate)(UA_Server *, UA_AccessControl *, const UA_EndpointDescription *,
                                         const UA_ByteString *, const UA_NodeId *, const UA_ExtensionObject *,
                                         void **);
static UA_StatusCode activate(UA_Server *s, UA_AccessControl *ac, const UA_EndpointDescription *ep,
                              const UA_ByteString *cert, const UA_NodeId *sid, const UA_ExtensionObject *tok,
                              void **sctx)
{
    UA_StatusCode rc = default_activate(s, ac, ep, cert, sid, tok, sctx);
    UA_Server_deleteSessionAttribute(s, sid, WRITER_KEY); /* a session can be activated again as another user */
    if (rc != UA_STATUSCODE_GOOD)
        return rc;
    if (tok->encoding >= UA_EXTENSIONOBJECT_DECODED &&
        tok->content.decoded.type == &UA_TYPES[UA_TYPES_USERNAMEIDENTITYTOKEN]) {
        const UA_UserNameIdentityToken *u = tok->content.decoded.data;
        int secure = ep->securityMode == UA_MESSAGESECURITYMODE_SIGNANDENCRYPT;
        if (secure) {
            UA_Variant v;
            UA_Variant_setScalar(&v, (void *)(uintptr_t)&u->userName, &UA_TYPES[UA_TYPES_STRING]);
            if (UA_Server_setSessionAttribute(s, sid, WRITER_KEY, &v) != UA_STATUSCODE_GOOD)
                secure = 0;
        }
        audit(SLOG2_INFO, "user %.*s logged in (%s)", (int)u->userName.length, (const char *)u->userName.data,
              secure ? "may write" : ep->securityMode == UA_MESSAGESECURITYMODE_SIGNANDENCRYPT
                                         ? "read-only: session attribute not set"
                                         : "read-only: channel not SignAndEncrypt");
    }
    return UA_STATUSCODE_GOOD;
}

static UA_Byte access_level(UA_Server *s, UA_AccessControl *ac, const UA_NodeId *sid, void *sctx,
                            const UA_NodeId *nid, void *nctx)
{
    (void)ac; (void)sctx;
    UA_Byte level = UA_ACCESSLEVELMASK_READ | UA_ACCESSLEVELMASK_HISTORYREAD;
    struct point *p = point_of(nctx);
    char user[64];
    if (p && p->commandable && (UA_NodeId_equal(nid, &p->pv) || UA_NodeId_equal(nid, &p->pa)) &&
        writer_of(s, sid, user, sizeof user))
        level |= UA_ACCESSLEVELMASK_WRITE;
    return level;
}

static UA_UInt32 no_rights(UA_Server *s, UA_AccessControl *ac, const UA_NodeId *sid, void *sctx, const UA_NodeId *nid,
                           void *nctx)
{
    (void)s; (void)ac; (void)sid; (void)sctx; (void)nid; (void)nctx;
    return 0; /* no client may change attributes such as DisplayName */
}

static UA_Boolean no_exec(UA_Server *s, UA_AccessControl *ac, const UA_NodeId *sid, void *sctx, const UA_NodeId *mid,
                          void *mctx)
{
    (void)s; (void)ac; (void)sid; (void)sctx; (void)mid; (void)mctx;
    return false;
}

static UA_Boolean no_exec_obj(UA_Server *s, UA_AccessControl *ac, const UA_NodeId *sid, void *sctx,
                              const UA_NodeId *mid, void *mctx, const UA_NodeId *oid, void *octx)
{
    (void)s; (void)ac; (void)sid; (void)sctx; (void)mid; (void)mctx; (void)oid; (void)octx;
    return false;
}

static UA_Boolean no_add_node(UA_Server *s, UA_AccessControl *ac, const UA_NodeId *sid, void *sctx,
                              const UA_AddNodesItem *it)
{
    (void)s; (void)ac; (void)sid; (void)sctx; (void)it;
    return false;
}

static UA_Boolean no_add_ref(UA_Server *s, UA_AccessControl *ac, const UA_NodeId *sid, void *sctx,
                             const UA_AddReferencesItem *it)
{
    (void)s; (void)ac; (void)sid; (void)sctx; (void)it;
    return false;
}

static UA_Boolean no_del_node(UA_Server *s, UA_AccessControl *ac, const UA_NodeId *sid, void *sctx,
                              const UA_DeleteNodesItem *it)
{
    (void)s; (void)ac; (void)sid; (void)sctx; (void)it;
    return false;
}

static UA_Boolean no_del_ref(UA_Server *s, UA_AccessControl *ac, const UA_NodeId *sid, void *sctx,
                             const UA_DeleteReferencesItem *it)
{
    (void)s; (void)ac; (void)sid; (void)sctx; (void)it;
    return false;
}

/* ---------- PKI folder and user accounts ---------- */

static int read_file(const char *path, UA_ByteString *out)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    struct stat st;
    if (fstat(fileno(f), &st) != 0 || st.st_size <= 0 || st.st_size > 1 << 20 ||
        UA_ByteString_allocBuffer(out, (size_t)st.st_size) != UA_STATUSCODE_GOOD) {
        fclose(f);
        return -1;
    }
    size_t n = fread(out->data, 1, out->length, f);
    fclose(f);
    if (n != out->length) {
        UA_ByteString_clear(out);
        return -1;
    }
    return 0;
}

static int write_file(const char *path, const UA_ByteString *b, mode_t mode)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd == -1)
        return -1;
    int ok = write(fd, b->data, b->length) == (ssize_t)b->length;
    return close(fd) == 0 && ok ? 0 : -1;
}

static void make_dirs(const char *pki)
{
    static const struct { const char *sub; mode_t mode; } d[] = {
        { "", 0755 }, { "/own", 0755 }, { "/own/certs", 0755 }, { "/own/private", 0700 },
        { "/trusted", 0755 }, { "/trusted/certs", 0755 }, { "/rejected", 0755 }, { "/rejected/certs", 0755 },
    };
    char path[256];
    for (size_t i = 0; i < sizeof d / sizeof d[0]; i++) {
        snprintf(path, sizeof path, "%s%s", pki, d[i].sub);
        mkdir(path, d[i].mode);
    }
}

/* the server's own certificate: load it, or make a self-signed one on first start */
static int own_certificate(const char *pki, UA_ByteString *cert, UA_ByteString *key, const UA_Logger *log)
{
    char cpath[256], kpath[256];
    snprintf(cpath, sizeof cpath, "%s/own/certs/cert.der", pki);
    snprintf(kpath, sizeof kpath, "%s/own/private/key.der", pki);
    if (read_file(cpath, cert) == 0 && read_file(kpath, key) == 0)
        return 0;
    UA_ByteString_clear(cert);
    UA_ByteString_clear(key);
    char host[64] = "localhost", cn[96], dns[96];
    gethostname(host, sizeof host);
    host[sizeof host - 1] = '\0';
    snprintf(cn, sizeof cn, "CN=uagwd@%s", host);
    snprintf(dns, sizeof dns, "DNS:%s", host);
    UA_String subject[] = { UA_STRING("O=qnx-hackathon gateway"), UA_STRING(cn) };
    UA_String san[] = { UA_STRING("URI:" GW_URI), UA_STRING(dns) };
    UA_UInt16 days = 3650, bits = 2048;
    UA_KeyValueMap params = UA_KEYVALUEMAP_NULL;
    UA_KeyValueMap_setScalar(&params, UA_QUALIFIEDNAME(0, "expires-in-days"), &days, &UA_TYPES[UA_TYPES_UINT16]);
    UA_KeyValueMap_setScalar(&params, UA_QUALIFIEDNAME(0, "key-size-bits"), &bits, &UA_TYPES[UA_TYPES_UINT16]);
    UA_StatusCode rc = UA_CreateCertificate(log, subject, 2, san, 2, UA_CERTIFICATEFORMAT_DER, &params, key, cert);
    UA_KeyValueMap_clear(&params);
    if (rc != UA_STATUSCODE_GOOD) {
        fprintf(stderr, "uagwd: cannot create the server certificate: %s\n", UA_StatusCode_name(rc));
        return -1;
    }
    if (write_file(kpath, key, 0600) != 0 || write_file(cpath, cert, 0644) != 0) {
        fprintf(stderr, "uagwd: cannot save the server certificate in %s: %s\n", pki, strerror(errno));
        return -1;
    }
    audit(SLOG2_INFO, "new server certificate %s", cpath);
    return 0;
}

/* every file in <dir> ending in <suffix>; returns how many were read */
static size_t read_dir(const char *dir, const char *suffix, UA_ByteString *out, char (*names)[64], size_t max)
{
    DIR *d = opendir(dir);
    if (!d)
        return 0;
    size_t n = 0, sl = strlen(suffix);
    struct dirent *e;
    while (n < max && (e = readdir(d))) {
        size_t l = strlen(e->d_name);
        if (l <= sl || strcmp(e->d_name + l - sl, suffix) || l - sl >= 64)
            continue;
        char path[384];
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        UA_ByteString_init(&out[n]);
        if (read_file(path, &out[n]) != 0)
            continue;
        if (names)
            snprintf(names[n], sizeof names[n], "%.*s", (int)(l - sl), e->d_name);
        n++;
    }
    closedir(d);
    return n;
}

/* certificate checks of the secure channel: keep a copy of each refused client certificate */
static UA_StatusCode (*default_verify)(UA_CertificateGroup *, const UA_ByteString *);
static char rejected_dir[256];

static UA_StatusCode verify(UA_CertificateGroup *g, const UA_ByteString *cert)
{
    UA_StatusCode rc = default_verify(g, cert);
    if (rc != UA_STATUSCODE_GOOD && rejected_dir[0]) {
        UA_ByteString thumb;
        char name[320];
        unsigned h = 2166136261u; /* FNV-1a of the certificate, for a stable file name */
        for (size_t i = 0; i < cert->length; i++)
            h = (h ^ cert->data[i]) * 16777619u;
        snprintf(name, sizeof name, "%s/client-%08x.der", rejected_dir, h);
        thumb = *cert;
        if (write_file(name, &thumb, 0644) == 0)
            audit(SLOG2_WARNING, "client certificate refused (%s), saved as %s", UA_StatusCode_name(rc), name);
    }
    return rc;
}

int main(int argc, char **argv)
{
    const char *bconf = NULL, *kconf = NULL, *pki = GW_HOME "/etc/opcua", *secret = GW_HOME "/etc/secret";
    unsigned port = 4840;
    int opt;
    while ((opt = getopt(argc, argv, "b:k:p:w:P:U:v")) != -1) {
        switch (opt) {
        case 'b': bconf = optarg; break;
        case 'k': kconf = optarg; break;
        case 'p': port = (unsigned)atoi(optarg); break;
        case 'w': write_prio = (unsigned)atoi(optarg); break;
        case 'P': pki = optarg; break;
        case 'U': secret = optarg; break;
        case 'v': verbose = 1; break;
        default: goto usage;
        }
    }
    if (!bconf || !kconf || port == 0 || port > 65535 || write_prio < 1 || write_prio > 16 || write_prio == 6)
        goto usage;
    uint32_t instance = 2600;
    char name[64] = "QNX-building-gateway";
    audit_open();
    load_server(kconf, &instance, name, sizeof name);
    if (load_points(bconf) <= 0)
        return 1;

    /* server certificate, trusted client certificates, user accounts */
    const UA_Logger *log = UA_Log_Stdout;
    UA_ByteString cert = UA_BYTESTRING_NULL, key = UA_BYTESTRING_NULL;
    make_dirs(pki);
    if (own_certificate(pki, &cert, &key, log) != 0)
        return 1;
    char dir[256];
    snprintf(dir, sizeof dir, "%s/trusted/certs", pki);
    UA_ByteString trusted[MAX_TRUSTED];
    size_t ntrusted = read_dir(dir, ".der", trusted, NULL, MAX_TRUSTED);
    snprintf(rejected_dir, sizeof rejected_dir, "%s/rejected/certs", pki);
    UA_ByteString pw[MAX_USERS];
    char users[MAX_USERS][64];
    UA_UsernamePasswordLogin logins[MAX_USERS];
    size_t nusers = 0;
    {
        /* <secret>/opcua-<user>.pw, made by gateway/opcua-users.sh */
        UA_ByteString all[MAX_USERS];
        char names[MAX_USERS][64];
        size_t n = read_dir(secret, ".pw", all, names, MAX_USERS);
        for (size_t i = 0; i < n; i++) {
            if (strncmp(names[i], "opcua-", 6) || !names[i][6]) {
                UA_ByteString_clear(&all[i]);
                continue;
            }
            while (all[i].length && (all[i].data[all[i].length - 1] == '\n' || all[i].data[all[i].length - 1] == '\r'))
                all[i].length--;
            snprintf(users[nusers], sizeof users[nusers], "%s", names[i] + 6);
            pw[nusers] = all[i];
            logins[nusers].username = UA_STRING(users[nusers]);
            logins[nusers].password = pw[nusers];
            nusers++;
        }
    }

    UA_ServerConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    UA_StatusCode crc = UA_ServerConfig_setDefaultWithSecurityPolicies(&cfg, (UA_UInt16)port, &cert, &key, NULL, 0,
                                                                       NULL, 0, NULL, 0);
    UA_ByteString_clear(&cert);
    UA_ByteString_clear(&key);
    /* The trust list is always set here: with an empty list, open62541 1.5.10 leaves its default
     * certificate check in place, which accepts every client certificate. */
    if (crc == UA_STATUSCODE_GOOD) {
        UA_TrustListDataType list;
        UA_TrustListDataType_init(&list);
        list.specifiedLists = UA_TRUSTLISTMASKS_TRUSTEDCERTIFICATES;
        list.trustedCertificates = trusted;
        list.trustedCertificatesSize = ntrusted;
        UA_NodeId app = UA_NS0ID(SERVERCONFIGURATION_CERTIFICATEGROUPS_DEFAULTAPPLICATIONGROUP);
        UA_NodeId usr = UA_NS0ID(SERVERCONFIGURATION_CERTIFICATEGROUPS_DEFAULTUSERTOKENGROUP);
        crc = UA_CertificateGroup_Memorystore(&cfg.secureChannelPKI, &app, &list, cfg.logging, NULL);
        if (crc == UA_STATUSCODE_GOOD)
            crc = UA_CertificateGroup_Memorystore(&cfg.sessionPKI, &usr, &list, cfg.logging, NULL);
    }
    for (size_t i = 0; i < ntrusted; i++)
        UA_ByteString_clear(&trusted[i]);
    if (crc != UA_STATUSCODE_GOOD) {
        fprintf(stderr, "uagwd: server configuration: %s\n", UA_StatusCode_name(crc));
        return 1;
    }
    UA_String_clear(&cfg.applicationDescription.applicationUri);
    cfg.applicationDescription.applicationUri = UA_STRING_ALLOC(GW_URI);
    UA_LocalizedText_clear(&cfg.applicationDescription.applicationName);
    cfg.applicationDescription.applicationName = UA_LOCALIZEDTEXT_ALLOC("en", name);
    static UA_GlobalNodeLifecycle lifecycle = { .createOptionalChild = optional_child, .generateChildNodeId = child_id };
    cfg.nodeLifecycle = &lifecycle;
    default_verify = cfg.secureChannelPKI.verifyCertificate;
    cfg.secureChannelPKI.verifyCertificate = verify;

    /* anonymous login for reading; user name and password for writing (UA_AccessControl_default checks the
     * password, the server encrypts the password token also on SecurityPolicy None endpoints) */
    UA_StatusCode arc = UA_AccessControl_default(&cfg, true, NULL, nusers, logins);
    for (size_t i = 0; i < nusers; i++)
        UA_ByteString_clear(&pw[i]);
    if (arc != UA_STATUSCODE_GOOD) {
        fprintf(stderr, "uagwd: access control: %s\n", UA_StatusCode_name(arc));
        return 1;
    }
    default_activate = cfg.accessControl.activateSession;
    cfg.accessControl.activateSession = activate;
    cfg.accessControl.getUserAccessLevel = access_level;
    cfg.accessControl.getUserRightsMask = no_rights;
    cfg.accessControl.getUserExecutable = no_exec;
    cfg.accessControl.getUserExecutableOnObject = no_exec_obj;
    cfg.accessControl.allowAddNode = no_add_node;
    cfg.accessControl.allowAddReference = no_add_ref;
    cfg.accessControl.allowDeleteNode = no_del_node;
    cfg.accessControl.allowDeleteReference = no_del_ref;

    UA_Server *s = UA_Server_newWithConfig(&cfg);
    if (!s) {
        fprintf(stderr, "uagwd: cannot create the server\n");
        return 1;
    }
    size_t idx;
    if (UA_Server_getNamespaceByName(s, UA_STRING(BACNET_URI), &idx) != UA_STATUSCODE_GOOD) {
        fprintf(stderr, "uagwd: the BACnet information model is not built in\n");
        UA_Server_delete(s);
        return 1;
    }
    ns_bac = (UA_UInt16)idx;
    ns_gw = UA_Server_addNamespace(s, GW_URI);
    if (build(s, instance, name)) {
        UA_Server_delete(s);
        return 1;
    }
    sync_points(s, NULL);
    UA_Server_addRepeatedCallback(s, sync_points, NULL, 500, NULL);
    int ncmd = 0;
    for (int i = 0; i < npts; i++)
        ncmd += pts[i].commandable;
    audit(SLOG2_INFO,
          "\"%s\" on opc.tcp port %u, %d points (%d commandable) in %d equipment views; %zu users, "
          "%zu trusted client certificates; writes at priority %u",
          name, port, npts, ncmd, nviews, nusers, ntrusted, write_prio);
    UA_StatusCode rc = UA_Server_runUntilInterrupt(s);
    UA_Server_delete(s);
    return rc == UA_STATUSCODE_GOOD ? 0 : 1;

usage:
    fprintf(stderr, "usage: uagwd -b bacnet-objects.conf -k connections.conf [-p port] [-w priority] [-P pki-dir] "
                    "[-U secret-dir] [-v]\n");
    return 2;
}
