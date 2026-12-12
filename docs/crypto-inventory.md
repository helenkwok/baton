# Crypto inventory: post-quantum readiness and crypto agility

Every link of the gateway that uses (or could use) cryptography: which algorithms it uses today, whether a quantum
computer could break it, and how the algorithm can be changed. Checked 2026-12-06.

**How each row was checked:** *Tested* = a handshake or endpoint list observed against the running gateway.
*Read* = taken from the code, the configuration or the library binaries, not observed on the wire.

## What "quantum-safe" means here

- **Key exchange** (how a session key is agreed) is the urgent part. Traffic recorded today can be decrypted later
  once the key exchange is broken ("store now, decrypt later"). RSA, ECDH and X25519 are all breakable by a large
  quantum computer. The fix in use today is a **hybrid**: X25519 plus ML-KEM-768 (FIPS 203), safe if either holds.
- **Signatures** (certificates, host keys) only need to hold while they are in use, so they are less urgent.
  RSA, ECDSA and Ed25519 are not quantum-safe; ML-DSA (FIPS 204) replaces them once clients accept it.
- **Symmetric crypto** (AES, HMAC-SHA-256) is not broken by quantum computers; 256-bit keys keep a wide margin.

## The links

| Link | Library on the gateway | Key exchange | Signature / authentication | Symmetric | Quantum-safe today? | How it is checked |
|---|---|---|---|---|---|---|
| oBIX server (HTTPS) | OpenSSL 3.6.3 at run time | **X25519MLKEM768** with OpenSSL 3.5+ clients; X25519 with older ones | ECDSA P-256 self-signed certificate; HTTP Basic login | AES-256-GCM (TLS 1.3) | **Key exchange yes** (hybrid); signature no | Tested |
| OPC UA server (uagwd) | open62541 1.5.10 with OpenSSL | RSA key transport (policies Basic256Sha256, Aes128_Sha256_RsaOaep, Aes256_Sha256_RsaPss) | RSA-2048 self-signed certificate; user name + password for writing | AES-128/256-CBC, HMAC-SHA-256 | **No**; the OPC Foundation has published no post-quantum policy (see finding 4) | Tested (endpoint list) |
| LoRaWAN uplinks from The Things Stack (ttsd) | libmosquitto + OpenSSL 3.6.3 | X25519 (the TTN server offers no hybrid) | Server's RSA certificate; API key | TLS 1.3 (AEAD cipher) | **No**, decided by the server | Tested (handshake from a host with OpenSSL 3.5) |
| Weather (weatherd, forecastd) to Open-Meteo | libcurl 8.15.0 + OpenSSL 3.6.3 | X25519 (the server offers no hybrid) | Server's RSA certificate | TLS 1.3 (AEAD cipher) | **No**, decided by the server; public data, nothing secret | Tested (same) |
| SSH (administration) | OpenSSH 10.3 (Pi image) | **`mlkem768x25519-sha256`** (hybrid) since 6 Dec; classical `curve25519-sha256@libssh.org`, ECDH, DH-GEX kept for older clients | Ed25519 host and user keys (the Pi's 10.3 has no post-quantum signature; see finding 1) | AES-CTR, HMAC-SHA-2 | **Key exchange yes** with OpenSSH 9.9+ clients; signature no | Tested (`ssh -v`: `kex: algorithm: mlkem768x25519-sha256`; forcing curve25519 still connects) |
| SNMPv3 to UPS/PDU cards (snmpcd) | net-snmp 5.9 + OpenSSL | none (shared passphrases) | HMAC-SHA-256 (also 384/512/SHA-1) | AES-128 | **Yes** (symmetric only); AES-128 is the weakest margin | Read |
| LoRa radio frames (lorad) | OpenSSL 3.6.3 | none (shared 256-bit key) | HMAC-SHA-256, cut to a 4-byte tag; time counter against replay | none (readings not secret) | **Yes** (symmetric); the short tag is a classical limit, documented in the code | Read |
| LoRaWAN radio (sensor to network) | in the sensors and TTN | none (shared AES-128 keys per LoRaWAN spec) | AES-128-CMAC | AES-128-CTR | **Yes** (symmetric); fixed by the LoRaWAN specification | Read (spec) |
| MQTT broker (mosquitto), port 8883 | mosquitto 2.0 + OpenSSL 3.6.3 | **X25519MLKEM768** with OpenSSL 3.5+ clients; X25519 with older ones | ECDSA P-256 self-signed certificate; password file | AES-256-GCM (TLS 1.3) | **Key exchange yes** (hybrid); signature no | Tested (`openssl s_client` 3.5.5: TLSv1.3, `Negotiated TLS1.3 group: X25519MLKEM768`) |
| MQTT broker (mosquitto), port 1883 | mosquitto 2.0 | **none: plain TCP** | password file | none | n/a, not encrypted at all; still used by the supervisors: see finding 2 | Tested (connections listed on the gateway) |
| BACnet/IP, Modbus TCP/RTU, KNX, M-Bus | bacnet-stack, libmodbus, own code, libmbus | none | none | none | n/a, these protocols as used here have no crypto | Read |
| askd (questions), usdd (3D model) | own code | none: plain TCP/HTTP, IP allow-list, read-only | none | none | n/a | Read |
| Gateway backup | GNU tar over SSH | (SSH, above) | SHA-256 checksum file | none | archive is not encrypted; secrets are left out on purpose | Read |
| Boot image, security policy file | QNX IFS, secpol.bin | n/a | **not signed** (the Pi 4 image has no secure boot) | n/a | n/a: nothing to break, but also nothing stops a swapped image | Read |

## Crypto agility: how each algorithm can be changed

| Link | Change by | Notes |
|---|---|---|
| oBIX | **nothing to change**: the TLS groups come from OpenSSL's defaults | It became hybrid because the Pi image's OpenSSL is 3.6.3; built and run against the SDK's OpenSSL 3.0.20 it would be classical. The certificate is a file (`<cert-dir>/cert.pem`) that can be replaced. |
| ttsd, weatherd, forecastd | nothing: OpenSSL offers the hybrid first | They switch to hybrid as soon as the servers support it. |
| SSH | one line of `sshd_config` (`KexAlgorithms`) | Configuration only, no rebuild; done on 6 Dec with a reload, no reboot. |
| MQTT (8883) | nothing for the key exchange (OpenSSL defaults); the certificate is a file | Same as oBIX: an ML-DSA certificate can be swapped in once the clients accept one. |
| OPC UA | security policies are negotiated per endpoint | A new policy needs an open62541 build that has it; uagwd adds every policy the library offers. The draft profile in finding 4 also forbids silent fallback to a classical policy. |
| SNMPv3 | `auth=` per connection (SHA-256/384/512) | Privacy is fixed at AES-128 in snmpcd; AES-256 needs a net-snmp build with it and a small snmpcd change. |
| LoRa frames | byte 0 of every frame is a version | A new MAC algorithm can be a new version, with old and new nodes side by side. |
| LoRaWAN | none | Fixed by the specification. |

## Findings and proposed fixes

1. **SSH key exchange is classical because of the image's configuration.** The Pi image's `sshd_config.d` drop-in
   sets `KexAlgorithms` to an older list that leaves out `mlkem768x25519-sha256`, which the sshd supports and
   OpenSSH uses by default. **Fixed on the gateway, 6 Dec:** `mlkem768x25519-sha256` put first in that line (the old
   list kept after it), checked with `sshd -t`, and sshd reloaded with SIGHUP, which keeps open sessions. A new
   connection now negotiates it; a client limited to curve25519 still connects. Possibly worth reporting to QNX.
   Signatures: OpenSSH added a hybrid ML-DSA-44 + Ed25519 signature as an experiment in 10.4 (not enabled by
   default, name `ssh-mldsa44-ed25519@openssh.com`) and enabled it in 10.6 under the final name
   `ssh-mldsa44-ed25519`; keys made with the experimental version must be made again
   ([release notes](https://www.openssh.org/releasenotes.html)). The SDK's OpenSSH 10.4 has only the experimental
   name (found in the binaries), the Pi's 10.3 has neither, so SSH host and user keys stay Ed25519 for now. This is
   a crypto-agility lesson in itself: an early adopter of the experimental name has to re-key when the name changes.
   OpenSSH 10.1+ clients warn when the key exchange is not post-quantum (`WarnWeakCrypto`, on by default;
   [openssh.org/pq.html](https://www.openssh.org/pq.html)); 10.6 adds the same option to sshd to log such clients.
2. **MQTT is unencrypted on the network.** The broker listens on all interfaces on port 1883, so supervisor logins
   and commands cross the LAN in clear text. This is a classical gap, not a quantum one. **Half done, 6 Dec:** a TLS
   listener on 8883 (ECDSA P-256 certificate made on the gateway by `gateway/mqtt-tls-cert.sh`; hybrid
   X25519MLKEM768 key exchange tested). Still to do: move Home Assistant, OpenRemote and the Bento streams on the
   home server to 8883 (each pins the certificate), then bind 1883 to 127.0.0.1 for the gateway's own daemons.
   1883 stays on the LAN until then, because those clients use it today.
   Note: the image's `openssl` command (3.0.20 running on the 3.6.3 library) crashes on exit after `req -x509`
   has written its files, so the script checks the key and certificate instead of the exit status.
3. **oBIX keeps unsalted SHA-256 hashes of passwords.** Also classical. Fix: a salted, slow hash (PBKDF2 or scrypt,
   both in OpenSSL 3).
4. **OPC UA is RSA-only.** The OPC Foundation has published no post-quantum SecurityPolicy. The only concrete
   proposal is an individual IETF Internet-Draft,
   [draft-liu-iotops-pqc-uasc](https://datatracker.ietf.org/doc/draft-liu-iotops-pqc-uasc/) (revision -02,
   24 Nov 2026; not endorsed by the IETF or the OPC Foundation). It defines provisional policies for UA Secure
   Conversation over opc.tcp: ML-KEM-768 key establishment carried in the OpenSecureChannel nonces, ML-DSA
   signatures (ML-DSA-65 mandatory, -44 and -87 optional), HKDF-SHA-256 and AES-256-GCM, with no hybrid with a
   classical algorithm. Its identifiers are in a private `urn:open62541-pqc:` namespace, it changed incompatibly
   between -00 and -02 (key schedule, nonce layout, identifier suffix), its only implementation is a private
   open62541 fork tested against itself, and it has no published test vectors yet. The Pi's OpenSSL 3.6.3 has
   ML-KEM-768 and ML-DSA built in (algorithm names found in libcrypto; not exercised), so a QNX build would not
   need liboqs. Until there is a stable profile and a second implementation to test against, prefer SignAndEncrypt
   with Aes256_Sha256_RsaPss and keep OPC UA traffic on the plant network.
5. **Make the TLS choice visible.** Log the OpenSSL version and the negotiated group at start-up and per
   connection, so a deployment that falls back to classical key exchange is noticed.

Not checked: whether the supervisors (Home Assistant, OpenRemote) offer the hybrid group as TLS clients; ECC policy
support in this open62541 build.
