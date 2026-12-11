# swagstream wire protocol, v0 draft (wire version 1)

Owner: host-session-net. Status: **v0 draft, 2026-12-11.** This is the contract between the host (`swagstreamd`),
the Android client and `common/`. The reference implementation is `common/` (C++20); where this text and
`common/include/swag/protocol.h` disagree, fix one of them in the same commit and note it in BOARD.md.

Design sources: research 03 §2.8, §4.3, §5 and §8; 01 §9-§11; 02 §8.

## 0. Conventions

- All integers are **little-endian** (both ends are LE; `common/` uses explicit load/store helpers anyway).
- `uN`/`iN` = unsigned/signed N-bit integer. Offsets are in bytes from the start of the structure.
- **Clocks.** Each side timestamps with its own `CLOCK_MONOTONIC` in microseconds (host: same base as DRM
  page-flip events; Android: same base as `System.nanoTime()`, choreographer and present fences). `ts32` is the
  low 32 bits of that µs clock; compare with wrap-around (serial) arithmetic, `int32_t(a - b)`. 64-bit `ts64`
  only appears in clock sync.
- **Extensibility rule.** Every fixed-layout body may be extended by appending fields. Receivers ignore bytes past
  what they know and treat missing trailing fields as 0. Removing or reordering fields bumps the wire version.
- One UDP socket on the host, port **9900** (media, control, input, handshake, pairing). Discovery on **9901**.
  The client uses one media socket and MAY use a second socket for input (different DSCP); the host identifies a
  client by `session_id` + successful decryption, not by source port.
- Max datagram (UDP payload) default **1472** bytes (IPv4, MTU 1500, no fragmentation, never jumbo frames). The
  client may lower it in `CLIENT_CAPS`; the host never sends larger UDP payloads than negotiated.

## 1. Outer header (every packet on port 9900)

16 bytes, always in clear, always authenticated (AEAD associated data) once a session exists.

| Off | Type | Field | Notes |
|---|---|---|---|
| 0 | u8 | `version` | wire version, **1** for this spec |
| 1 | u8 | `type` | packet type, table below |
| 2 | u16 | `flags` | type specific; bit 15 = `RETRANSMIT` for video |
| 4 | u32 | `session_id` | host-assigned in `HOST_HELLO`; 0 for handshake/pairing |
| 8 | u32 | `seq` | per-direction packet counter of this session, starts at 0, +1 for **every** packet sent in that direction (all types). Doubles as AEAD nonce. Never reused under one key |
| 12 | ts32 | `send_ts` | sender clock at the moment the packet was handed to the kernel (or its scheduled SO_TXTIME) |

Packet types:

| type | Name | Dir | Encrypted | Section |
|---|---|---|---|---|
| 0x01 | `CLIENT_HELLO` | c→h | no (MAC) | §3 |
| 0x02 | `HOST_HELLO` | h→c | no (MAC) | §3 |
| 0x03 | `HELLO_REJECT` | h→c | no | §3 |
| 0x10 | `PAIR_START` | c→h | no | §4 |
| 0x11 | `PAIR_CHALLENGE` | h→c | no | §4 |
| 0x12 | `PAIR_RESPONSE` | c→h | no | §4 |
| 0x13 | `PAIR_CONFIRM` | h→c | no | §4 |
| 0x14 | `PAIR_FAIL` | h→c | no | §4 |
| 0x20 | `VIDEO` | h→c | yes | §6 |
| 0x21 | `AUDIO` | h→c | yes | §9 |
| 0x22 | `INPUT` | c→h | yes | §8 |
| 0x23 | `CONTROL` | both | yes | §7 |
| 0x24 | `PROBE` | h→c | yes | padding-only packets for capacity probing (§7.4); payload = u32 probe_id + padding |

Packets with an unknown `version` or `type` are dropped silently. A packet that fails AEAD is dropped and counted
(`auth_fail`); it never ends a session.

## 2. Encryption

- AEAD: **AES-256-GCM** (cipher id 1). Fallback **ChaCha20-Poly1305-IETF** (cipher id 2) when either end lacks
  AES hardware (libsodium `crypto_aead_aes256gcm_is_available() == 0`). Chosen in the handshake.
- One key per direction: `k_c2h`, `k_h2c` (§3). Nonce (12 B) = `session_id` (u32 LE) ‖ `0x00000000` ‖ `seq` (u32 LE).
- Associated data = the 16-byte outer header. Ciphertext = encrypted payload, followed by the 16-byte tag.
- Encrypted packet = `outer header (16) ‖ ciphertext (n) ‖ tag (16)`: 32 bytes of overhead.
- **Replay window**: the receiver keeps the highest `seq` seen and a 4096-entry bitmap below it; duplicates and
  older packets are dropped *after* successful decryption (so forged packets cannot move the window).
- A session must be re-handshaken before `seq` reaches 2^32 − 2^20 in either direction (≈29 h at 40 k packets/s).

## 3. Session handshake (paired client)

Both ends hold a 32-byte `pair_key` from pairing (§4), keyed by `client_id` (host) and `host_id` (client).

**CLIENT_HELLO** (type 0x01, `session_id` = 0, `seq` = 0), body in clear:

| Off | Type | Field |
|---|---|---|
| 0 | u8 | `min_version` |
| 1 | u8 | `max_version` |
| 2 | u8 | `cipher_mask` (bit0 = AES-256-GCM, bit1 = ChaCha20-Poly1305) |
| 3 | u8 | reserved |
| 4 | 16 B | `client_id` |
| 20 | 16 B | `client_random` |
| 36 | 32 B | `client_eph` (X25519 public key, fresh per HELLO) |
| 68 | 16 B | `mac` = HMAC-SHA256(`pair_key`, outer header ‖ bytes 0..67)[0..16] |

The host looks up `client_id`. Unknown → `HELLO_REJECT` (body: u8 reason: 1 = not paired, 2 = bad MAC,
3 = version, 4 = busy). Bad MAC → `HELLO_REJECT` reason 2 at most once per second per source address.

**HOST_HELLO** (type 0x02, `session_id` = new random non-zero u32, `seq` = 0):

| Off | Type | Field |
|---|---|---|
| 0 | u8 | `version` (chosen) |
| 1 | u8 | `cipher` (1 or 2) |
| 2 | u16 | reserved |
| 4 | 16 B | `host_id` |
| 20 | 16 B | `host_random` |
| 36 | 32 B | `host_eph` |
| 68 | 16 B | `mac` = HMAC-SHA256(`k_hconf`, `th`)[0..16] |

Key schedule (`HKDF` = HKDF-SHA256, RFC 5869):
```
dh     = X25519(eph_priv, peer_eph)                       (reject all-zero result)
th     = SHA-256(CLIENT_HELLO packet ‖ HOST_HELLO packet without its mac)
prk    = HKDF-Extract(salt = pair_key, ikm = dh)
k_c2h  = HKDF-Expand(prk, "swag v1 c2h"   ‖ th, 32)
k_h2c  = HKDF-Expand(prk, "swag v1 h2c"   ‖ th, 32)
k_hconf= HKDF-Expand(prk, "swag v1 hconf" ‖ th, 32)
```
Forward secrecy comes from the ephemeral DH; mutual authentication from `pair_key`.

Retransmission: the client resends the identical `CLIENT_HELLO` every 250 ms until `HOST_HELLO` (max 20). The host
caches its `HOST_HELLO` per (`client_id`, `client_random`) for 10 s and resends the identical packet on duplicates.
The client's first encrypted packet (`CONTROL` with `CLIENT_CAPS`) proves its key; the host keeps the half-open
session for 5 s without it. A new HELLO from a `client_id` that already has a session replaces that session
(the host sends `BYE` reason "replaced" on the old one).

Lifecycle after the handshake:
```
c→h CONTROL{CLIENT_CAPS (R)}
h→c CONTROL{STREAM_CONFIG (R)}          (config_id = 1)
c→h CONTROL{START (R)}
h→c VIDEO... (first frame is an IDR), AUDIO..., CONTROL{FRAME_TIMING, HOST_STATS...}
c→h CONTROL{FRAME_ACK, TRAIN_REPORT, LOSS_REPORT, NACK, CLOCK_PING, CLIENT_STATS...}, INPUT...
either side: CONTROL{BYE (R)}
```
Timeouts: the client sends something (feedback, input keepalive or `KEEPALIVE`) at least every 100 ms. The host
ends the session after 3 s of silence (releasing all virtual input to neutral). The client shows "reconnecting"
after 500 ms without video while streaming and re-handshakes after 3 s.

Address migration: the host sends media to the source address of the most recent authenticated `CONTROL` packet
from the client's media socket (Wi-Fi roam / NAT rebinding survives). Input-socket packets never move it
(the client sets `flags` bit 0 = `FROM_INPUT_SOCKET` on packets sent from a separate input socket).

## 4. Pairing (PIN shown on the host)

Goal: derive a long-term 32-byte `pair_key` that an attacker who sees or sits in the middle of the exchange cannot
learn without guessing the PIN **online** (one guess per pairing attempt). A plain "X25519 + HMAC(PIN)
confirmation" is not enough: a man in the middle can brute-force a 6-digit PIN offline from the confirmation
value in well under a second. So the key exchange itself is PIN-bound: **CPace** (draft-irtf-cfrg-cpace) on
**ristretto255** (the X25519 curve family, libsodium `crypto_core_ristretto255_*`), followed by explicit key
confirmation in both directions.

- PIN: 6 decimal digits, generated by the host from a CSPRNG, shown on the host (daemon log + desktop
  notification + `$XDG_RUNTIME_DIR/swagstream/pin`). One PIN is valid for one attempt and 120 s.
- Host and client each have a random 16-byte id (`host_id`, `client_id`) created on first run, and a display name.

Messages (all in clear, `session_id` = 0):

**PAIR_START** c→h: `client_id`[16] ‖ `client_random`[16] ‖ u8 `name_len` ‖ `name` (UTF-8, ≤ 64 B).
The host creates a PIN (if none is pending for this `client_id`), shows it, and answers:

**PAIR_CHALLENGE** h→c: `host_id`[16] ‖ `host_random`[16] ‖ `Ya`[32] ‖ u8 `name_len` ‖ `name`.

The user types the PIN on the client. Both compute:
```
sid    = client_random ‖ host_random
G      = ristretto255_from_hash( SHA-512("swagstream-cpace-v1" ‖ PIN(6 ASCII digits) ‖ sid ‖ client_id ‖ host_id) )
Ya     = ya·G (host, ya random scalar)        Yb = yb·G (client)
K      = ya·Yb = yb·Ya                         (reject the identity element)
tp     = SHA-256(PAIR_START body ‖ PAIR_CHALLENGE body ‖ Yb)
isk    = SHA-512("swagstream-isk-v1" ‖ K ‖ tp)            (64 B)
conf_c = HMAC-SHA256(isk[0..32], "client" ‖ tp)
conf_h = HMAC-SHA256(isk[0..32], "host"   ‖ tp)
pair_key = isk[32..64]
```
**PAIR_RESPONSE** c→h: `Yb`[32] ‖ `conf_c`[32].
Host checks `conf_c` (constant time). OK → **PAIR_CONFIRM** h→c: `conf_h`[32]; the host stores
(`client_id`, name, `pair_key`, date). Client checks `conf_h`, then stores (`host_id`, name, `pair_key`).
Wrong → **PAIR_FAIL** h→c: u8 reason (1 = wrong PIN, 2 = expired, 3 = rate limited, 4 = pairing disabled); the
PIN is burnt and a new attempt starts with `PAIR_START`.

Rules: at most one pending pairing per host, at most 5 attempts per minute; the client retransmits
`PAIR_START`/`PAIR_RESPONSE` every 500 ms and the host answers duplicates with its cached reply. Unpairing = delete
the entry on either side (the next HELLO gets `HELLO_REJECT` 1).

## 5. Discovery (UDP 9901)

Client → broadcast 255.255.255.255:9901 (and/or the subnet broadcast), every 1 s while the host list is open:
`"SWAG"` ‖ u8 version ‖ u8 type = 1 (DISCOVER) ‖ u16 reserved ‖ `client_id`[16] (zero if none).
Host → unicast reply: `"SWAG"` ‖ u8 version ‖ u8 type = 2 (ANNOUNCE) ‖ u16 `media_port` ‖ `host_id`[16] ‖
u8 `min_version` ‖ u8 `max_version` ‖ u8 `paired` (1 if `client_id` is known) ‖ u8 `name_len` ‖ `name`.
Unencrypted, no secrets. mDNS `_swagstream._udp` may be added later with the same TXT fields; manual IP entry
must always work.

## 6. Video

### 6.1 Units

A **frame** (`frame_id`, u32, +1 per encoded frame, never reused in a session) is split into **stripes**
(`stripe_id` < `stripe_count`, see `STREAM_CONFIG.stripe_mode`): independent decode units (column stripes, each
its own decoder) or slices of one access unit (client concatenates them in order before decoding).
A stripe's bytes are cut into one or more **FEC blocks**; each block = `k` data shards + `m` parity shards,
`k + m ≤ 255`, all shards of a block the same size `S` (see §6.2 for the offsets). Parity: systematic Reed-Solomon over GF(2^8)
(Cauchy matrix, the `cm256` construction): any `k` of the `k + m` shards rebuild the block.
The bitstream is Annex B with parameter sets in band (repeated in every IDR).

### 6.2 VIDEO packet (type 0x20), encrypted payload

| Off | Type | Field | Notes |
|---|---|---|---|
| 0 | u32 | `frame_id` | |
| 4 | u8 | `stripe_id` | |
| 5 | u8 | `stripe_count` | 0 = not known yet (sub-frame readback): the stripe flagged `LAST_STRIPE` ends the frame |
| 6 | u8 | `block_id` | FEC block within the stripe |
| 7 | u8 | `block_count` | blocks in this stripe |
| 8 | u8 | `shard_index` | `< k` data, `≥ k` parity |
| 9 | u8 | `k` | data shards in this block (1..254) |
| 10 | u8 | `m` | parity shards in this block (0..254−k) |
| 11 | u8 | `config_id` | which `STREAM_CONFIG` this frame belongs to |
| 12 | u32 | `block_bytes` | real bytes in this block's data shards (before padding) |
| 16 | u32 | `stripe_bytes` | total bytes of the stripe (lets the client allocate once) |
| 20 | ts32 | `capture_ts` | host clock: DRM flip / capture time of the frame |
| 24 | u16 | `ref_delta` | `frame_id − reference frame id`; 0 = intra (IDR or intra-only codec) |
| 26 | u8 | `vflags` | bit0 `KEYFRAME`, bit1 `LAST_STRIPE` (this stripe is the frame's last), bit2 `PARAM_SETS`, bit3 `PRIORITY` (header-critical block, gets extra parity) |
| 27 | u8 | `codec` | 1 HEVC, 2 AV1, 3 H.264, 4 PyroWave |
| 28 | S bytes | `shard` | data or parity shard |

Header = 28 B, so with the 32 B of AEAD framing the max shard is `max_datagram − 60` (1412 B at 1472).

Block layout inside a stripe: every block except the last carries exactly `k·S` bytes (no padding), so the byte
offset of block *b* is `b · block_bytes` for *b* < `block_count − 1`, and `stripe_bytes − block_bytes` for the
last block (which holds the remainder; its last data shard is zero-padded).

### 6.3 Sender rules

- Send each stripe **as soon as it is encoded**: data shards first in index order, then its parity. Never wait for
  the whole frame.
- Block size: at most 128 data shards per block (smaller blocks → earlier recovery, cheap RS).
- Parity count per block: `m = clamp(ceil(k · fec_ratio), min_parity, 254 − k)`, `fec_ratio` from the adaptive
  FEC controller (start 5 %, `min_parity` 1; up to 30 % in bursty loss); `PRIORITY` blocks get +1.
- Pacing: the host paces each stripe at the congestion controller's rate (§7.4) using `SO_MAX_PACING_RATE`
  (fq) or `SO_TXTIME`, falling back to user-space pacing. UDP GSO batches whole runs of equal-size shards.
- The host keeps the shards of the last 4 frames for NACK repair. A repaired shard is re-sent with a new `seq`
  and `flags` bit 15 `RETRANSMIT`.
- DSCP: video AF41 (34).

### 6.4 Receiver rules

- A block is complete when `k` distinct shards arrived (decode RS if any data shard is missing). A stripe is
  complete when all its blocks are; a frame when all stripes are.
- A frame is **valid** if it is complete and (`ref_delta == 0` or frame `frame_id − ref_delta` is valid).
  Only valid frames go to the decoder; this is the ACK-based reference contract (03 §4.3).
- Send `FRAME_ACK` the moment a frame becomes valid (§7.2). Loss detection is time based (RACK style): a block is
  overdue when packets whose `send_ts` is more than ~300 µs newer than the block's newest shard have arrived, or
  when nothing arrived for the frame for 1.5 ms; then `NACK` the missing shards right away (only as many as
  needed to reach `k`), at most once per 4 ms per block. Retransmitted shards (`RETRANSMIT` flag) are left out of
  `TRAIN_REPORT` timing.
- Stale frames: if frame *n+1* is valid before *n*, drop *n* (latest-frame-wins).

## 7. Control (type 0x23)

### 7.1 Framing and reliability

Decrypted payload = one or more messages back to back:

| Off | Type | Field |
|---|---|---|
| 0 | u8 | `msg_type` |
| 1 | u8 | `mflags` (bit0 `RELIABLE`) |
| 2 | u16 | `body_len` |
| 4 | u32 | `msg_id` (present only if `RELIABLE`; per-direction counter) |
| 4/8 | … | body |

Reliable messages are acknowledged with `CTRL_ACK` (can share the packet with other messages); the sender
retransmits every `max(2·srtt, 20 ms)` up to 50 times, then treats the session as broken. Receivers de-duplicate
by `msg_id` (keep the last 1024 ids) and process reliable messages **unordered** (each one is self-contained).
Unreliable messages are latest-wins state or periodic reports. DSCP: CS6 (48) for control.

### 7.2 Message types

| id | Name | Dir | R | Body |
|---|---|---|---|---|
| 0x01 | `CTRL_ACK` | both | – | u8 n ‖ n × u32 `msg_id` |
| 0x02 | `CLIENT_CAPS` | c→h | R | §7.3; may be re-sent mid-session (setting/display change, §7.3.1) |
| 0x03 | `STREAM_CONFIG` | h→c | R | §7.3 |
| 0x04 | `START` | c→h | R | u8 `config_id` (the config the client is ready for) |
| 0x05 | `BYE` | both | R | u8 reason (0 user, 1 timeout, 2 replaced, 3 error, 4 host shutdown) |
| 0x06 | `REQUEST_CONFIG` | c→h | R | same layout as `STREAM_CONFIG`, 0 = "no preference" per field (bitrate cap, mode, codec, resolution, fps, HDR) |
| 0x07 | `REQUEST_IDR` | c→h | R | u32 `last_valid_frame` (fallback only; normal loss handling is ACK-based) |
| 0x08 | `KEEPALIVE` | both | – | empty |
| 0x09 | `HDR_METADATA` | h→c | R | u8 `config_id` ‖ u8 + u16 reserved ‖ u32 `from_frame` (first frame whose SEI carries it) ‖ 24 B mastering display (§7.3 layout) ‖ u16 `max_cll` ‖ u16 `max_fall`. Static metadata changed inside the current config: the decoder keeps running, the client updates `KEY_HDR_STATIC_INFO` / `setHdrMetadata` |
| 0x0A | `DISPLAY_LUMINANCE` | c→h | R | u16 `seq` ‖ u16 `sdr_white_nits` ‖ u16 `peak_nits` ‖ u16 `min_millinits` ‖ u16 `brightness_1e4` ‖ u8 `flags` (bit0 = still changing) ‖ u8 reserved. What the panel shows *now*, in PQ signal nits: `sdr_white_nits` = the PQ level that looks as bright as the user's SDR white at the current brightness, `peak_nits` = highest PQ level that still gets brighter (0 = keep). Sent on every change; the host keeps the newest `seq` (mod 2¹⁶) and applies at most one per 200 ms, as a tone-map retarget with **no IDR and no new SEI** (§7.3.2) |
| 0x10 | `FRAME_ACK` | c→h | – | u32 `newest_valid` ‖ u32 `valid_bitmap` (bit i = frame `newest_valid−1−i` valid) ‖ ts32 `complete_ts` (client clock when `newest_valid` became valid) |
| 0x11 | `TRAIN_REPORT` | c→h | – | per frame: u32 `frame_id` ‖ u16 `pkts_rx` ‖ u16 `pkts_sent` (from k+m sums of blocks seen) ‖ u32 `bytes_rx` ‖ ts32 `first_send` ‖ ts32 `last_send` (host clock, echoed from outer headers of the first/last arriving packet) ‖ ts32 `first_rx` ‖ ts32 `last_rx` (client clock) ‖ u16 `fec_used` (shards rebuilt) ‖ u16 reserved |
| 0x12 | `LOSS_REPORT` | c→h | – | u32 `highest_seq` ‖ u32 `rx_total` ‖ u32 `lost_total` (seq gaps not filled within 50 ms) ‖ u32 `reordered_total` ‖ u16 `max_burst` (last interval) ‖ u16 `interval_ms` ‖ u32 `frames_lost_total` ‖ u32 `frames_fec_recovered_total` |
| 0x13 | `NACK` | c→h | – | u8 n ‖ n × { u32 `frame_id`, u8 `stripe_id`, u8 `block_id`, u16 reserved, u64 `missing` (bit i = shard i missing, first 64 shards) } |
| 0x14 | `CLOCK_PING` | both | – | u32 `ping_id` ‖ ts64 `t1` |
| 0x15 | `CLOCK_PONG` | both | – | u32 `ping_id` ‖ ts64 `t1` (echo) ‖ ts64 `t2` (rx) ‖ ts64 `t3` (tx) |
| 0x16 | `CLIENT_STATS` | c→h | – | §7.5 |
| 0x17 | `HOST_STATS` | h→c | – | §7.5 |
| 0x18 | `FRAME_TIMING` | h→c | – | u32 `frame_id` ‖ ts32 `capture` ‖ ts32 `capture_done` ‖ ts32 `encode_start` ‖ ts32 `encode_end` ‖ ts32 `first_send` ‖ ts32 `last_send` ‖ u32 `frame_bytes` ‖ u32 `target_bitrate_kbps` |
| 0x19 | `VSYNC_REPORT` | c→h | – | ts64 `last_vsync` (client clock) ‖ u32 `period_ns` ‖ i32 `present_margin_us` (how early the newest frame was ready before its latch; negative = late) |
| 0x20 | `RUMBLE` | h→c | – | u8 `pad_index` ‖ u8 reserved ‖ u16 `low` ‖ u16 `high` ‖ u16 `duration_ms` (latest wins; host repeats 3× over 10 ms) |
| 0x21 | `PAD_LED` | h→c | – | u8 `pad_index` ‖ u8 r ‖ u8 g ‖ u8 b |

The client sends `FRAME_ACK` + `TRAIN_REPORT` together as soon as a frame completes (one small packet per
frame), `LOSS_REPORT` every 100 ms, `CLIENT_STATS` every 1 s. The last `FRAME_ACK` is repeated in every later
control packet until a newer one exists.

### 7.3 Capabilities and stream config

**CLIENT_CAPS** body:

| Off | Type | Field |
|---|---|---|
| 0 | u16 | `display_w` (landscape px, e.g. 1920) |
| 2 | u16 | `display_h` (1080) |
| 4 | u32 | `refresh_mhz` (millihertz, 120000 for 120 Hz; panel measured value if known, e.g. 120000) |
| 8 | u32 | `codec_mask` (bit0 HEVC Main, bit1 HEVC Main10, bit2 AV1 Main, bit3 AV1 Main10, bit4 H.264 High, bit5 PyroWave 4:2:0, bit6 PyroWave 4:4:4) |
| 12 | u8 | `max_decoders` (parallel decoder instances usable for stripes) |
| 13 | u8 | `hdr` display HDR types (bit0 HDR10 PQ, bit1 HLG, bit2 HDR10+, bit3 Dolby Vision; from `Display.getHdrCapabilities().getSupportedHdrTypes()`) |
| 14 | u16 | `max_datagram` |
| 16 | u32 | `max_bitrate_kbps` (user cap; 0 = host decides) |
| 20 | u16 | `panel_max_nits` (desired max luminance, `getDesiredMaxLuminance()`) |
| 22 | u16 | `panel_min_millinits` (`getDesiredMinLuminance()` × 1000, e.g. 323 for 0.323 nits) |
| 24 | u8 | `audio_channels` (2) |
| 25 | u8 | `audio_frame_ms_x10` (50 = 5 ms) |
| 26 | u16 | reserved |
| 28 | u32 | `features` (bit0 NACK, bit1 FRAME_ACK reference selection, bit2 column stripes, bit3 slices-in-AU, bit4 phase alignment / VSYNC_REPORT, bit5 audio redundancy, bit6 touch, bit7 motion) |
| 32 | u16 | `want_w` ‖ +34 u16 `want_h` ‖ +36 u32 `want_fps_mhz` (0 = match display) |
| 40 | u8 | `hdr_pref` (user setting: 0 auto, 1 on, 2 off) ‖ +41 u8 reserved |
| 42 | u16 | `panel_max_avg_nits` (`getDesiredMaxAverageLuminance()`) |
| 44 | 8 × u16 | `panel_primaries`: display gamut R, G, B, white as (x, y) in 0.00002 units (0 = unknown → host assumes P3-D65) |
| 60 | u16 | `hdr_sdr_white_pq_nits`: PQ level the client shows as bright as the user's SDR white (0 = unknown) |
| 62 | u16 | `hdr_peak_pq_nits`: PQ peak to map highlights to (0 = unknown) |

Offsets 40+ were added for HDR (2026-12-11); a client that stops at 40 B decodes as "pref auto, no gamut".
Offsets 60/62 (HDR display target) are optional: a 60 B body decodes as 0 = today's behaviour. When the client
re-sends CLIENT_CAPS with new values, the host applies them like DISPLAY_LUMINANCE (§7.3.2): live, no IDR, and again
after a video restart.

**STREAM_CONFIG** body:

| Off | Type | Field |
|---|---|---|
| 0 | u8 | `config_id` (1, 2, …; frames carry it) |
| 1 | u8 | `codec` (as in §6.2) |
| 2 | u8 | `bit_depth` (8/10) |
| 3 | u8 | `chroma` (0 4:2:0, 1 4:4:4) |
| 4 | u16 | `width` ‖ +6 u16 `height` |
| 8 | u32 | `fps_mhz` |
| 12 | u32 | `bitrate_kbps` (initial target; the CC moves it, see HOST_STATS) |
| 16 | u8 | `stripe_mode` (0 whole frame, 1 slices in one AU, 2 independent column stripes) |
| 17 | u8 | `stripe_count` |
| 18 | u16 | reserved |
| 20 | 8 × u16 | `stripe_x[8]` (left edge of each column stripe; widths follow from the next edge / `width`) |
| 36 | u8 | `colour_primaries` ‖ +37 u8 `transfer` ‖ +38 u8 `matrix` ‖ +39 u8 `full_range` (ITU-T H.273 codes) |
| 40 | 24 B | HDR10 mastering display metadata, SMPTE ST 2086 in HEVC SEI field order but little-endian: (x,y) u16 for **G, B, R**, white (x,y) u16 (0.00002 units), u32 `max_lum`, u32 `min_lum` (0.0001 cd/m²). All zero in SDR |
| 64 | u16 | `max_cll` ‖ +66 u16 `max_fall` |
| 68 | u8 | `audio_codec` (1 Opus) ‖ +69 u8 `audio_channels` ‖ +70 u16 `audio_frame_samples` (240 = 5 ms @ 48 kHz) |
| 72 | u32 | `features` (accepted subset of the client's) |
| 76 | u8 | `dynamic_range` (0 SDR, 1 HDR10 PQ, 2 HLG) ‖ +77 u8 reserved |
| 78 | u16 | `tonemap_max_nits` ‖ +80 u16 `tonemap_avg_nits` ‖ +82 u16 `tonemap_min_millinits`: the display volume the host tone-maps to (0 in SDR) |

A new `STREAM_CONFIG` (higher `config_id`, wrapping 255 → 1) may arrive at any time (mode change); the next frame
with that `config_id` is an IDR. Bitrate changes inside a config do **not** need a new config.

Colour fields use ITU-T H.273 codes and match the bitstream VUI: SDR = primaries 1 / transfer 1 / matrix 1
(BT.709, limited range); HDR10 = primaries 9 (BT.2020) / transfer 16 (SMPTE ST 2084 PQ) / matrix 9 (BT.2020 NCL),
limited range, 10-bit only. The client configures the decoder and output surface from the config
(`KEY_COLOR_STANDARD`, `KEY_COLOR_TRANSFER`, `KEY_COLOR_RANGE`, `KEY_HDR_STATIC_INFO` built from `mastering` +
`max_cll`/`max_fall`; surface dataspace BT2020_PQ + `setHdrMetadata`), see docs/design/HDR.md.

#### 7.3.1 HDR negotiation and mid-session switching

- The host picks HDR10 when all hold: `hdr` has bit0, `hdr_pref` ≠ off, HEVC Main10 (or AV1 Main10) is decodable,
  the host setting allows it (`swagstreamd --hdr auto|on|off`, default auto) and the host video source can produce
  HDR10. Otherwise SDR in 10-bit (Main10, BT.709) when possible, else 8-bit. Auto and on behave the same in v0.
- Tone-mapping happens on the **host** to the client's panel: `tonemap_*` = the client's `panel_max_nits` (1000 if
  unknown), `panel_max_avg_nits` (= peak if unknown), `panel_min_millinits`. The mastering metadata then describes
  that volume: primaries = `panel_primaries` (P3-D65 if unknown), `max_lum` = peak, `min_lum` = panel min,
  `max_cll` = peak, `max_fall` = average. So the client display never has to tone-map again.
- **Switching** (HDR on/off from the client's setting, display change): the client re-sends `CLIENT_CAPS` with the
  new values (reliable). If anything the stream depends on changes, the host sends a new `STREAM_CONFIG`
  (`config_id` + 1), restarts its encoder with the new colour setup and the first frame of the new config is an IDR.
  Frame ids keep increasing across the switch; frames of the old config that are still in flight complete or
  expire as usual. The client reconfigures its decoder/surface when the first frame with the new `config_id`
  arrives (not when `STREAM_CONFIG` arrives), and acks the new config with `START`. No reconnect, no new session.
- Equivalent shortcut: `REQUEST_CONFIG` with `transfer` = 16 (want HDR10 PQ) or 1 (want SDR) sets `hdr_pref` to
  on / off on the host side and triggers the same re-negotiation (`ClientSession::request_config`).
- The **bitstream is the truth**: the host reads the colour of every key frame it encodes (VUI transfer + the
  mastering/CLL SEI) and keeps the client's view in step. A colour-space change the host did not get asked for
  (e.g. host `--hdr auto` follows the compositor and KWin switched the desktop SDR ↔ HDR) also produces a new
  `STREAM_CONFIG` ahead of that IDR. `STREAM_CONFIG` values computed before the first frame are a best guess; if the
  first IDR's SEI differs, `HDR_METADATA` (`from_frame` = that IDR) follows at once.
- Metadata-only changes inside a config (tone-map target changed, content light level changed) use `HDR_METADATA`;
  the client applies them from `from_frame` on without recreating the decoder.
- Host colour modes (`swagstreamd --hdr`): `auto` = HDR when the client allows it **and** the captured desktop is
  HDR (test pattern: HDR whenever allowed); `on` = HDR whenever the client allows it; `off` = SDR.

#### 7.3.2 Live brightness (DISPLAY_LUMINANCE)

The panel's HDR output follows the brightness slider (Odin 2: no HDR boost), so a fixed tone-map target is only
right at one slider position. The client sends `DISPLAY_LUMINANCE` whenever its effective levels change; the
client side defines the values (android-video). The host:
- maps the content's reference white there: KWin's SDR brightness for KMS capture, 203 nits otherwise. This is a
  linear-light gain `sdr_white_nits / reference` in the CSC pass;
- then tone-maps (BT.2390) from `content max × gain` down to `peak_nits`;
- coalesces the updates: the newest `seq` wins, at most one apply per 200 ms, so a slider drag gives about
  5 updates per second;
- changes only CSC parameters: no encoder reset, no IDR, and the SEI mastering/CLL values of the current config
  stay as they were. The client must not tone-map again from the SEI (it asked for these levels).

A colour-mode change or a CLIENT_CAPS display change still goes the §7.3.1 way (IDR + new SEI). The host keeps the
last `sdr_white_nits` across those changes.


### 7.4 Congestion control (SFT-CC, Pudica-style; 03 §5.3)

The host runs the controller; the client only reports facts (`TRAIN_REPORT`, `LOSS_REPORT`, `FRAME_ACK`).
Per report: `Ts = last_send − first_send`, `Tr = last_rx − first_rx`, one-way-delay sample
`d = last_rx − last_send` (offset cancels in the trend), `C = bytes_rx / Tr` when `Tr > Ts`.
Rate update once per frame: increase ~5 % when the queue-delay trend is flat and utilisation is low; decrease
toward 0.85·C when the trend rises or queue delay > 1 ms; cut to 0.7·C on loss with rising delay; loss with a
flat delay raises FEC instead of cutting. The new rate sets both the encoder bitrate and the pacing rate; the
frame-size cap is `C × 0.45 × frame interval`. `PROBE` packets may be sent in idle gaps to measure capacity.

### 7.5 Stats

`CLIENT_STATS` (1 Hz): u32 `frames_rx` ‖ u32 `frames_decoded` ‖ u32 `frames_presented` ‖ u32 `frames_dropped`
‖ u32 `frames_repeated` ‖ u16 `decode_us_p50` ‖ u16 `decode_us_p99` ‖ u16 `net_us_p50` (first→last packet)
‖ u16 `present_late` ‖ i16 `rssi_dbm` ‖ u16 `link_mbps` ‖ u16 `audio_underruns` ‖ u16 `audio_buffer_ms_x10`.

`HOST_STATS` (1 Hz): u32 `target_bitrate_kbps` ‖ u32 `actual_bitrate_kbps` ‖ u32 `est_capacity_kbps` ‖
u16 `fec_permille` ‖ u16 `capture_us_p50` ‖ u16 `encode_us_p50` ‖ u16 `encode_us_p99` ‖ u16 `send_us_p50`
‖ u16 `nack_repairs` ‖ u32 `frames_sent` ‖ u32 `idr_count` ‖ i32 `clock_offset_us` (host − client, host estimate).

Per-stage latency: the client joins `FRAME_TIMING` (host stages) with its own per-frame timestamps through clock
sync (§7.6) and logs CSV keyed by `frame_id`.

### 7.6 Clock sync

NTP-style 4 timestamps on the media socket: the pinger sends `CLOCK_PING{t1}`, the peer answers immediately with
`CLOCK_PONG{t1, t2, t3}`, the pinger records `t4`. `rtt = (t4 − t1) − (t3 − t2)`,
`offset = ((t2 − t1) + (t3 − t4)) / 2` (peer − self). The client pings at 20 Hz while streaming (and 50 Hz for the
first second). Keep samples in the lowest 10 % of RTT over a sliding 20 s window and fit offset + drift with a
linear regression. DSCP CS6 so pings share the input queue class.

## 8. Input (type 0x22, client → host)

Unreliable and redundant, no head-of-line blocking. Every record is a **full state** (idempotent) except text.
Decrypted payload: u8 `record_count` ‖ records:

| Off | Type | Field |
|---|---|---|
| 0 | u8 | `kind` (1 gamepad, 2 mouse, 3 keyboard, 4 touch, 5 text) |
| 1 | u8 | `index` (gamepad slot 0..15; 0 otherwise) |
| 2 | u16 | `body_len` |
| 4 | u32 | `input_seq` (per (kind, index) stream, +1 per new state) |
| 8 | ts32 | `client_ts` (when the OS delivered the event; for input latency stats) |
| 12 | … | body |

Host rule: for each (kind, index), apply records with `input_seq` > last applied, in `input_seq` order, then
`SYN`. Client rule: on every change send a packet with the new state **plus the previous 2 states of that
stream** (so a press+release between two lost packets still arrives) and the current state of every other active
stream; repeat the packet once ~1 ms later; keepalive every 8 ms while any state is non-neutral, every 100 ms
otherwise. DSCP CS6 (48) (maps to WMM AC_VO). When the session ends or times out the host resets every device
to neutral.

Bodies:
- **Gamepad (1)**: u8 `pad_type` (0 = disconnected/remove, 1 Xbox 360/One-like, 2 DualSense) ‖ u8 `pflags`
  (bit0 has motion) ‖ u16 reserved ‖ u32 `buttons` ‖ i16 `lx` ‖ i16 `ly` ‖ i16 `rx` ‖ i16 `ry` (−32768..32767,
  +y = down, as on Linux and Android) ‖ u16 `lt` ‖ u16 `rt` (0..65535) ‖ optional motion: i16 `gyro[3]`
  (1/16 °/s) ‖ i16 `accel[3]` (1/4096 g).
  `buttons` bits: 0 A, 1 B, 2 X, 3 Y, 4 LB, 5 RB, 6 BACK/SELECT, 7 START, 8 GUIDE, 9 LS, 10 RS, 11 DPAD_UP,
  12 DPAD_DOWN, 13 DPAD_LEFT, 14 DPAD_RIGHT, 15 MISC/SHARE, 16 TOUCHPAD_CLICK, 17-20 paddles P1-P4.
  The host creates the virtual device on the first state with `pad_type != 0` and removes it on `pad_type == 0`.
- **Mouse (2)**: i32 `acc_dx` ‖ i32 `acc_dy` (accumulated relative motion since session start, wraps; the host
  injects `acc − last_acc`) ‖ u32 `buttons` (bit0 left, 1 right, 2 middle, 3 back, 4 forward) ‖ i32 `acc_wheel_v`
  ‖ i32 `acc_wheel_h` (1/120 notch units, accumulated) ‖ u8 `abs_valid` ‖ u8 reserved ‖ u16 `abs_x` ‖ u16 `abs_y`
  (0..65535 across the streamed picture).
- **Keyboard (3)**: u8 `pressed[32]`: bitmap of Linux evdev key codes 0..255 (Android hardware keys deliver the
  same scan codes; the client maps the rest).
- **Touch (4)**: u8 `count` ‖ u8 reserved[3] ‖ `count` × { u8 `id`, u8 `flags`, u16 `x`, u16 `y` (0..65535 across
  the streamed picture), u16 `pressure` (0..65535) }. A contact that disappears is lifted.
- **Text (5)**: UTF-8 string, event semantics (applied once per `input_seq`, redundancy only for loss).

## 9. Audio (type 0x21)

Opus, 48 kHz, stereo, **5 ms frames (240 samples)**, `OPUS_APPLICATION_RESTRICTED_LOWDELAY`, CBR 128-256 kbit/s.
Decrypted payload:

| Off | Type | Field |
|---|---|---|
| 0 | u32 | `audio_seq` (+1 per Opus frame) |
| 4 | ts32 | `capture_ts` (host clock of the first sample) |
| 8 | u8 | `codec` (1 Opus) |
| 9 | u8 | `channels` |
| 10 | u16 | `frame_samples` |
| 12 | u8 | `redundancy` r (0..2) |
| 13 | u8 | reserved |
| 14 | u16 | `len0` ‖ Opus frame `audio_seq` ‖ then for i = 1..r: u16 `len_i` ‖ Opus frame `audio_seq − i` |

The client decodes the newest frame it has not played; a gap is filled from a later packet's redundant copy or
by Opus PLC. DSCP EF (46). Default r = 1 (≈2× a few hundred bytes per 5 ms: negligible next to video).

## 10. Defaults and limits (v0)

| Item | Value |
|---|---|
| Media port / discovery port | 9900 / 9901 (range 9900-9909 reserved) |
| Max datagram | 1472 |
| Max data shards per FEC block | 128 (k + m ≤ 255) |
| Initial FEC ratio | 5 %, ≥ 1 parity per block |
| NACK repair buffer | last 4 frames |
| Retransmit (reliable control) | max(2·srtt, 20 ms), 50 tries |
| Session timeout | 3 s silence |
| Clock ping rate | 20 Hz (50 Hz first second) |
| Input keepalive | 8 ms active, 100 ms idle; each change sent twice, with last 2 states |
| Audio | Opus 48 kHz stereo 5 ms, redundancy 1 |
| DSCP | video AF41 (34), audio EF (46), input + control + clock CS6 (48) |

## 11. Open items (to settle with measurements)

- Whether `send_ts` should be the scheduled `SO_TXTIME` or the actual hand-off time (only matters with etf).
- DSCP → WMM mapping on the Odin and the TP-Link AP (03 §9 experiment); values above are the starting point.
- Leopard-RS (GF(2^16)) if PyroWave frames need > 255 shards per block (not for Mode A).
- Phase alignment control loop on top of `VSYNC_REPORT` (M2).
