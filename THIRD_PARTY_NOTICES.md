# Third-party notices

`third_party/uxplay-raop/` is a trimmed, vendored copy of the `lib/`
directory from [UxPlay](https://github.com/FDH2/UxPlay) (commit
`64a7dd0fa09aefd643bd895c437bba9573e13ac4`, as pulled in by
[mika314/obs-airplay](https://github.com/mika314/obs-airplay) at the time
this was vendored, 2026-08-09). This is the AirPlay/RAOP *protocol* layer
only — RTSP/RTP handling, pairing, HTTP parsing, mDNS advertisement, and the
FairPlay authentication handshake. It does **not** include UxPlay's
GStreamer-based video/audio renderers or its `uxplay` CLI front-end (neither
is a dependency of anything vendored here — confirmed by inspection, no
`gst`/GStreamer includes anywhere in `lib/`).

Original per-file license headers are preserved verbatim; do not strip them.

## License breakdown

Most of `third_party/uxplay-raop/` (`raop.c`, `raop_rtp.c`,
`raop_rtp_mirror.c`, `raop_buffer.c`, `raop_ntp.c`, `pairing.c`, `dnssd.c`,
`httpd.c`, `http_request.c`, `http_response.c`, `byteutils.c`, `logger.c`,
`netutils.c`, `utils.c`, `mirror_buffer.c`, and their headers) is:

> **GNU Lesser General Public License v2.1 (or later)**
> Copyright (C) 2011-2012 Juho Vähä-Herttua, and (for `raop_rtp_mirror.c`,
> added later for AirPlay 2 mirroring support) Copyright (c) 2019 dsafa22.

Two required files are **not** LGPL and change the terms for the compiled
whole:

- **`crypto.c` / `crypto.h`** — GPLv3 (pulled in from
  [RPiPlay](https://github.com/FD-/RPiPlay), Copyright (C) 2019 Florian
  Draschbacher, Copyright (C) 2020 Jaslo Ziska). Included directly by
  `raop.c`.
- **`fairplay_playfair.c` / `fairplay.h` / `playfair/`** — the FairPlay
  authentication handshake. `playfair/` (the actual reverse-engineered
  cryptographic implementation: `playfair.c`, `omg_hax.c`, `hand_garble.c`,
  `modified_md5.c`, `sap_hash.c`) is explicitly **GPLv3**, per
  `playfair/LICENSE.md` — the same license as the rest of
  [UxPlay](https://github.com/FDH2/UxPlay) itself (see
  `UXPLAY-LICENSE-GPLv3.txt` in this directory), which notably includes
  GPLv3 §3's explicit anti-DMCA-anti-circumvention clause. `fairplay_playfair.c`
  itself (the small shim connecting `raop.c` to `playfair/`, containing the
  hardcoded FairPlay-v1 reply-message bytes) has no separate per-file header
  but is clearly part of the same GPLv3 project. `raop.c` calls into this
  directly (`fairplay_setup`/`fairplay_init`) — it is required for the
  authentication handshake to complete, not optional/legacy code.
- **`llhttp/`** — MIT License, Copyright Fedor Indutny 2018
  (`llhttp/LICENSE-MIT`).

## doubletake (sender direction, `jit.airplay.send~`)

The *receive* direction above is only half the project. The **sender** side
(`jit.airplay.send~`) cannot be built from the vendored UxPlay code: that code
is receiver-only in a cryptographic sense, not merely an architectural one. A
receiver's FairPlay replies are a hardcoded table and it only ever *decrypts*
the sender's `ekey` (`playfair_decrypt()`); a sender must instead construct a
valid m1/m3 exchange and *wrap* the key. Nothing in `playfair/` runs in that
direction.

That missing half comes from
[omarroth/doubletake](https://github.com/omarroth/doubletake), an AirPlay 2
mirroring **sender** written in Go, which implements client-side FairPlay SAP
(`internal/airplay/fpsap.go`, `fpsap_tables.go`, `fairplay_sap.go`,
`fairplay_message.go`) along with SRP-6a PIN pairing and the mirror
packetization:

> **GNU Lesser General Public License v3.0 (or later)** for current versions;
> **GNU General Public License v3.0 (or later)** for v0.3.2 and earlier.

A C++ port of that protocol layer into `jit.airplay.send~` is a **derivative
work** of doubletake and carries its LGPL-3.0 terms — including LGPL §4's
requirement that users be able to relink the combined work against a modified
version of the library, which is awkward for a statically-linked Max external
distributed as a `.mxo`. Preserve upstream attribution in ported files, and
resolve the relinking question before any public redistribution.

Note also that doubletake's client-side FairPlay SAP raises the same
DMCA/anti-circumvention-adjacent exposure discussed below for `playfair` — it
is the same class of reverse-engineered authentication material, pointed in the
opposite direction.

See [`prototype/airplay-send-spike/FINDINGS.md`](prototype/airplay-send-spike/FINDINGS.md)
for how this dependency was identified and validated.

## Practical consequence

`crypto.c` (GPLv3) is a required, non-optional dependency of `raop.c`. A
compiled binary linking this vendored code is therefore a combined work
incorporating GPLv3 code, regardless of the LGPL-2.1 license on most of the
surrounding files — GPLv3's copyleft terms govern redistribution of the
whole. This code is being used here for personal/hobbyist experimentation,
consistent with how UxPlay, RPiPlay, and similar open-source AirPlay
receivers have operated for years; revisit this file before any public
redistribution of a built `jit.airplay` external.

The FairPlay authentication component specifically re-implements Apple's
FairPlay v1 handshake using cryptographic material extracted via reverse
engineering circa 2011-2012 and republished as GPLv3 (`playfair`) — this
carries DMCA/anti-circumvention-adjacent legal exposure distinct from
ordinary copyright licensing, independent of the GPLv3 grant itself. See
this project's own `README.md` / commit history around 2026-08-09 for the
fuller discussion that led to this decision.
