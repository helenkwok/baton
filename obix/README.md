# obix: a small oBIX 1.1 server library in C

oBIX (OASIS Open Building Information Exchange) is a REST protocol with XML documents for building-automation
points, used by Niagara-era systems and tools around them. Version 1.1 is an OASIS Committee Specification
(CS01, 2015); the technical committee closed in 2021. The open oBIX servers we found are older Java code or GPL C,
so this is a small permissive one: plain C11, POSIX threads, libxml2 and OpenSSL's libcrypto (random numbers),
Apache-2.0.

The library parses HTTP requests and answers them; it does not open sockets or do TLS. An application gives it
the bytes of each request and a few callbacks for its points, and sends back the bytes it gets. The QNX gateway's
`gateway/obixd.c` is one such application (TLS with OpenSSL, points from `/dev/bms`).

## What it serves

Under `/obix/`, following the CS01 standard library (`schemas/stdlib.obix`) and schema (`obix-v1.1.xsd`):

| Path | What |
|---|---|
| `/obix/` | lobby (`about`, `batch`, `watchService`, `tagspaces`, `encodings`, `bindings`, `points`, `units`) |
| `about/` | `obix:About` |
| `batch/` | POST a `obix:BatchIn` list of `obix:Read`, `obix:Write`, `obix:Invoke` uris; answer `obix:BatchOut` |
| `watchService/make/` | a client-polled `obix:Watch`: `add`, `remove`, `pollChanges`, `pollRefresh`, `delete`, writable `lease` |
| `points/<equipment>/<point>/` | `real` or `bool` with `is="obix:Point"`, value, unit, status, time; writable points are `obix:WritablePoint` (`writePoint`, or PUT) |
| `units/<name>/` | `obix:Unit` objects (symbol, SI dimension, scale, offset) for the units the points use: CS01 ships no unit database, so only `obix:units/celsius` and `obix:units/kilowatt`, which the specification itself names, are used as such |

Errors after a successful login are oBIX `err` objects in a 200 response, as the REST binding asks: the three
contracts CS01 defines (`obix:BadUriErr`, `obix:PermissionErr`, `obix:UnsupportedErr`), or a plain `err` with a
`display` text for anything else (out of range, malformed input, limits). The lobby's `encodings` list (`text/xml`)
and `bindings` list (`http`) are our choice of values: CS01 defines the lists, not what goes in them. XML
documents carry the namespace
`http://docs.oasis-open.org/obix/ns/201506` (the CS01 schema's target namespace); incoming documents are matched
by element and attribute names whatever their namespace, so 1.0-era clients that send none work too.

### Compatibility with Niagara-style clients

Most oBIX clients were written against Tridium Niagara stations, which add conventions of their own. The server
accepts them as well, without changing the spec-side answers:

- a point carries the slots `out` (displayName `Out`), `in1`..`in16` (the priority array) and `fallback`, and the
  ops `set` (write) and `auto` (relinquish);
- `/obix/config/` names the same points as `/obix/points/` (Niagara's station root);
- `$xx` escapes in names (`supply$2dair$2dtemp`) are decoded; a decoded character must be a letter, digit, `-`,
  `_` or `~`;
- a POST of a value to a writable point writes it;
- the watch's `lease` can be written as a number of milliseconds as well as a `reltime`;
- the hrefs inside a watch object are absolute URLs.

## Security

- Every request needs a login (HTTP Basic, so run it only over TLS); a user can read, or read and write.
- The HTTP parser is strict: CRLF line ends only, one `Content-Length` (required on PUT and POST, at most 64 KiB),
  no `Transfer-Encoding`, at most 8 KiB of header and 64 fields, and request targets of letters, digits and
  `-._~/$` only (no percent-encoding, no `.` or `..` segments, no query).
- XML input: no network access, no external entities, and a document with a DTD is refused.
- Every attribute value written is escaped; bounded watches (16 by default, 64 items each), each owned by the
  user who made it and dropped when its lease runs out.

## Tests

`make -C obix test` (needs gcc, pkg-config, libxml2 and OpenSSL development files) builds `test_obix.c` with
AddressSanitizer and UndefinedBehaviorSanitizer and runs the parser cases, the server against a fake point source
(reads, writes, roles, watches and leases, batch, escapes, DTDs, 5000-deep nesting), and 300 000 randomly
mutated logged-in requests: half mutate the raw bytes, half only the XML body with a correct length, so the XML
input and the handlers are reached (about 165 000 of them are answered with an oBIX document, each checked to be
well-formed). `obix/test-in-docker.sh` does the same in a throwaway Debian container.

Interoperability, against the gateway on the Raspberry Pi (12 Nov 2026):

| Client | Result |
|---|---|
| oBIX Java Toolkit (public domain, the 1.0-era reference toolkit) | lobby, about, reads, PUT, `writePoint`, `auto`, batch, polling watch with lease and delete: all work |
| `@risebt/obix-js` 1.2.8 (Node.js, Niagara-oriented) | read, write, batch, watch (add, pollChanges, pollRefresh, lease, remove, delete), errors: all work |
| PyPI `oBIX` 0.5.0 (Python, Niagara-oriented) | reads, `set`, `auto`, watch: work. Reading a read-only Boolean point fails inside the client, which needs at least two slots of the point's type; its 0.5.0 package also misses its `pytz` dependency |
| VOLTTRON 9.3.0 Platform Driver, `obix` interface | `get_point`, `scrape_all` and the scheduled scrape published on the VOLTTRON bus, `set_point` (POST to the point, `$2d` escapes), with certificate verification on: all work. Its `revert_point` writes the old value back rather than relinquishing |

## Using it

```c
#include "obix.h"
struct obix_callbacks cb = { .ctx = me, .read = my_read, .write = my_write, .login = my_login };
struct obix_config cfg = { .server_name = "My site", .product_name = "my-gateway", .product_version = "1.0" };
struct obix_server *s = obix_server_new(&cfg, points, npoints, &cb);
/* per connection: */
long n = obix_http_parse(buf, len, &rq);           /* > 0 complete, 0 need more, < 0 HTTP error status */
if (n > 0) obix_server_handle(s, &rq, "https", &out, &res);   /* out: a complete HTTP response */
```

See `obix.h` for the details.
