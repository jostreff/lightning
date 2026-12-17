# Third-party notices

Lightning itself is **GPL-3.0-or-later** (see [`LICENSE`](../LICENSE)). It
contains no proprietary components and no commercial dual-licensing.

This file records the third-party software and assets that Lightning links
against or redistributes. It is written for the reader who wants to know what is
inside a released package — most importantly the Windows packages, where the
dependencies are shipped rather than resolved by a distribution.

Nothing listed here is authored by Lightning. Upstream binaries are redistributed
exactly as their projects built them and are never re-signed or re-labelled as
Lightning; see [`docs/windows-signing-inventory.md`](windows-signing-inventory.md).

## Runtime dependencies (linked)

| Component | Licence | How it ships |
|---|---|---|
| **Qt 6** (Core, Gui, Network, Qml, Quick, QuickControls2, Multimedia, Svg, plus platform/image/TLS/SQL plugins) | LGPL-3.0 (open-source edition) | Linux: distribution packages. Windows: redistributed DLLs and plugins, unmodified, dynamically linked |
| **matrix-rust-sdk** (`matrix-sdk`, `matrix-sdk-ui`, `matrix-sdk-base` 0.18) and its Rust dependency tree | Apache-2.0 | Statically linked into the Rust bridge; exact versions pinned in [`rust/Cargo.lock`](../rust/Cargo.lock) |
| **FFmpeg** runtime libraries (`avcodec`, `avformat`, `avutil`, `swresample`, `swscale`) | LGPL-2.1-or-later | Windows only, behind Qt Multimedia's FFmpeg backend; redistributed unmodified |
| **MinGW-w64 runtime** (`libgcc_s_seh-1.dll`, `libstdc++-6.dll`, `libwinpthread-1.dll`) | GCC Runtime Library Exception / MinGW-w64 licences | Windows only; the compiler runtime for the cross-built binary |
| **OpenSSL / rustls** and their transitive crates | Apache-2.0 / MIT / ISC as applicable | Per `rust/Cargo.lock`; TLS on Windows also uses the Schannel Qt TLS backend |
| **SQLite** | Public domain | Via Qt's SQL driver and the SDK's store |
| **libsecret** | LGPL-2.1-or-later | Linux only, for OS keyring storage. Windows uses the system Credential Manager |
| **GStreamer** (core, `-base`, `-good`, `-bad`) and `libnice`, `libsrtp2`, `libvpx`, `opus`, `orc`, `webrtc-audio-processing` | LGPL-2.1-or-later (libnice also MPL-1.1; libvpx/opus/libsrtp BSD) | The voice/video call media engine. deb and rpm declare them as dependencies; the AppImage, snap, Windows packages and the macOS bundle BUNDLE them |
| **glib / gobject / gio**, freetype, fontconfig, harfbuzz, graphene, ICU, libpng, libjpeg, libtiff, libwebp, PCRE2, expat, libffi, zlib, bzip2 | LGPL-2.1-or-later, MIT, BSD, FTL and similar, per project | Pulled in as dependencies of Qt and GStreamer; bundled by every self-contained format |

The complete, authoritative Rust dependency list with exact versions is
[`rust/Cargo.lock`](../rust/Cargo.lock). It is lock-file controlled and is not
updated incidentally.

## Local AI engines (not linked or shipped in this revision)

Local AI is not implemented here. No inference engine, `lightning-ai-*` helper
or model file is present, and the GUI process links none of them. The exact
source records, CPU flags and model-provenance rules are in
[`docs/local-ai-dependencies.md`](local-ai-dependencies.md).

When a package first ships a helper, its licence text must travel with that
package. The planned components are:

| Component | Licence |
|---|---|
| whisper.cpp | MIT |
| Tesseract | Apache-2.0 |
| Leptonica | BSD-2-Clause |
| llama.cpp | MIT |
| Bergamot / Marian | MPL-2.0 / MIT |
| SentencePiece | Apache-2.0 |
| ssplit-cpp | Apache-2.0 (code) and LGPL-2.1 (`nonbreaking_prefixes` data) |
| intgemm / simd_utils | MIT / BSD-2-Clause |
| pybind11 (not built; Python bindings off) | BSD-3-Clause |
| Ruy / cpuinfo | Apache-2.0 / BSD-2-Clause |
| bundled Marian closure: FAISS, yaml-cpp, spdlog | MIT / MIT / MIT |
| pathie-cpp / CLI11 | BSD-2-Clause / BSD-3-Clause |
| zlib / PCRE2 / ICU | Zlib / BSD-3-Clause / Unicode-3.0 and ICU |

Local AI model files are not redistributed by Lightning. The user downloads or
imports them; the planned catalog shows the publisher, licence and verified
size/hash. A model
shipped as a test fixture would be a bundled asset and must be listed here under
its own terms.

## What each package carries, and where it is

A self-contained package redistributes these libraries, so the licence text has
to travel with them. The AppImage, snap and macOS rows below describe the
**next** release: the licence staging for them landed after 0.9.8, and the
published 0.9.8 AppImage and snap carry only Lightning's GPL-3 and
gst-plugins-good while the published 0.9.8 macOS bundle carries none at all.

| Package | Licence texts it carries |
|---|---|
| **deb / rpm** | `/usr/share/doc/lightning/copyright` and `LICENSE` (the rpm, package `lightning-matrix`, uses `doc/lightning-matrix`). Nothing third-party is bundled — GStreamer and Qt are declared dependencies, so the distribution already ships their licences |
| **Flatpak** | Lightning's own; GStreamer and Qt come from the KDE runtime |
| **Windows** | `Lightning/licenses/`: Lightning's GPL-3, seven Qt directories, and fifteen under `lightning-gstreamer` (gstreamer-1.0, `-base`, `-good`, `-bad`, gst-plugins-rs, libnice, libsrtp, libvpx, opus, orc, zlib, webrtc-audio-processing, mingw-runtime, ffmpeg, bzip2). Plus `runtime-dependencies.json`, recording the exact set of PE files staged and their import graph |
| **AppImage / snap** | Lightning's GPL-3; `usr/share/doc/<pkg>/copyright` for ~235 packages, deployed by **linuxdeploy's own** `dpkg-query` pass and present since long before this round; and `usr/share/licenses/third-party/<pkg>.copyright`, a second pass derived from the payload that additionally covers the ten packages hand-staged past linuxdeploy's excludelist |
| **snap only** | Data files core24 lacks, staged from Debian: the **shared-mime-info** MIME database (GPL-2.0-or-later), **xkb-data** keymaps and **fontconfig-config** rules, each with its Debian copyright file at `usr/share/licenses/third-party/<pkg>.copyright` (build-snap.sh refuses to build without them) |
| **macOS** | `Contents/Resources/licenses/`: Lightning's GPL-3 and the **vendored** gst-plugins-good text from this repository. Whatever the upstream GStreamer framework itself carries is REPORTED in the job log and not yet asserted — nobody has listed that tree, and the build succeeds with a count of zero |

**Known gaps, stated rather than glossed.** The AppImage's FFmpeg closure
(`libavcodec`, `libavformat`, `libavutil` and the codec libraries they use) is
built from Debian's GPL-enabled FFmpeg and is therefore **GPL-2-or-later**, not
LGPL. The Windows package carries FFmpeg's LGPL texts for both FFmpeg builds it
ships: the GStreamer SDK's (`lightning-gstreamer/ffmpeg`, for gst-libav) and the
builder image's own (`lightning-ffmpeg`, for the Qt Multimedia backend). It does
not yet carry licence text for the Qt/GStreamer support libraries, and the macOS
bundle carries only part of its set. Both are tracked in
[`docs/open-items.md`](open-items.md); the corresponding-source offer those
GPL libraries require is an open decision recorded there.

## RNNoise (microphone noise suppression)

Vendored in the source tree, compiled into Lightning, statically linked. It is
what Settings -> Experimental -> RNNoise runs on the outgoing microphone.

| | |
|---|---|
| What | RNNoise, a recurrent-network noise suppressor by Jean-Marc Valin (Xiph.Org) |
| Version | **v0.2**, commit `904a876dce1f9ab8860c0a5000ed151f9f6eef58` (2024-04-14), from https://github.com/xiph/rnnoise |
| Where | [`third_party/rnnoise/`](../third_party/rnnoise/), with its own [`PROVENANCE.md`](../third_party/rnnoise/PROVENANCE.md) (exact files and sha256, how to update) |
| Code licence | BSD-3-Clause. Text: [`third_party/rnnoise/COPYING`](../third_party/rnnoise/COPYING) (Copyright (c) 2007-2017, 2024 Jean-Marc Valin; 2023 Amazon; 2017 Mozilla; 2005-2017 Xiph.Org Foundation; 2003-2004 Mark Borgerding). Authors: [`third_party/rnnoise/AUTHORS`](../third_party/rnnoise/AUTHORS) |
| What ships | The C sources above, unmodified, built as the static library `lightning_rnnoise`; the pre-trained model as generated C (`rnnoise_data.c`, about 29 MB of source, about 5.5 MB of weights in the binary). No `.pth`, no tooling, no download step |
| Model | `rnnoise_data-0b50c45.tar.gz` (the `model_version` of v0.2), sha256 `4ac81c5c0884ec4bd5907026aaae16209b7b76cd9d7f71af582094a2f98f4b43`, fetched once by hand from `https://media.xiph.org/rnnoise/models/` and committed as generated C. Never fetched at build or run time |
| Model licence | **Not stated by upstream.** The weights are an integral part of the upstream distribution and are treated as BSD-3-Clause by Debian and Gentoo (CC0 by Fedora), per upstream issue #284 (open, unanswered). Training data: CC0 noise, CC BY / CC BY-SA 4.0 speech. Full finding and the fallback option in `PROVENANCE.md`. Treated here as: distributed with the library under its BSD-3-Clause terms, with the residual uncertainty recorded |
| Binary redistribution | The BSD-3-Clause condition (reproduce the copyright notice and disclaimer with binaries) is met by shipping `COPYING` with every package and by this file |

## Automerge (collaborative documents)

The CRDT behind the shared plain-text document editor. It is a crates.io
dependency compiled into the Rust bridge and statically linked; the Flatpak
builds it from `cargo-sources.json`.

| | |
|---|---|
| What | Automerge **0.12.0**, `utf16-indexing` feature (text indices are UTF-16 code units, matching Qt's text offsets). No other features; the per-peer sync protocol is not used |
| Source | <https://crates.io/crates/automerge/0.12.0>, crate sha256 `2fb849130973a7808a167887f56b1e8bdc36b9b541542602dcb337f34aecf47b`. Exact locked versions and checksums are in [`rust/Cargo.lock`](../rust/Cargo.lock) and [`cargo-sources.json`](../cargo-sources.json) |
| Licence | MIT. MSRV 1.90; measured with cargo 1.98.0 / rustc 1.98.1 |
| Transitive crates it adds | `hexane` 1.0.0-alpha.5 (MIT); `hex` 0.4.3, `itertools` 0.15.0, `leb128` 0.2.6, `smol_str` 0.3.6, `hybrid-array` 0.4.12, `sha2` 0.11.0, `digest` 0.11.3, `block-buffer` 0.12.0, `crypto-common` 0.2.1, `const-oid` 0.10.2 and `borsh` 1.8.1 (MIT OR Apache-2.0); `zlib-rs` 0.6.7 (Zlib). `borsh` is lock-resolved through `smol_str`'s default-feature declaration but its weak `borsh?/std` feature stays off, so it is vendored, not compiled |
| Prerelease dependency | `hexane 1.0.0-alpha.5` (MIT, same Automerge repository) is the only prerelease in this lane; the review gate accepts or rejects it explicitly |
| `flate2` feature unification | Automerge asks for `flate2`'s `zlib-rs` feature with defaults off; `compression-codecs` (the reqwest gzip/deflate path), `deep_filter` and `tract-nnef` ask for its default `rust_backend`. The enabled set is `rust_backend = ["miniz_oxide", "any_impl"]`, `miniz_oxide = ["any_impl", "dep:miniz_oxide", "dep:crc32fast"]` and `zlib-rs = ["any_zlib", "dep:zlib-rs"]`. `any_zlib` makes `flate2/src/ffi/mod.rs` select the zlib-rs backend and compile the miniz_oxide backend out, so every consumer in the graph — reqwest gzip/deflate, DeepFilterNet model loading and tract-nnef — now runs zlib-rs. `miniz_oxide` stays compiled because `rust_backend` still activates it, but it is no longer the active backend; compressed bytes may differ while remaining valid gzip/zlib/deflate. Both shipping configurations — the default and `--no-default-features` (DeepFilterNet off) — keep `zlib-rs` active; `rust/tests/offline/run.sh` asserts those normal/build feature trees with dev-dependency activation excluded |
| Duplicate families | Automerge requires `sha2` 0.11, so the lock carries it beside the SDK's `sha2` 0.10.9 (and the matching `digest`/`block-buffer`/`crypto-common`/`const-oid` lines). Both compile; existing callers keep 0.10.9 |
| Matrix SDK | `matrix-sdk`, `matrix-sdk-ui` and `matrix-sdk-base` stay pinned at 0.18.0; this lane changes no SDK version |

`rust/tests/flate2_contract.rs` checks zlib-produced reference streams and
gzip/zlib/deflate round-trips under this graph; `rust/tests/offline/run.sh`
asserts the feature tree and the offline vendored build.

## Bundled assets

All bundled fonts are open-licensed; the licence text ships next to each one in
[`data/fonts/`](../data/fonts).

| Asset | Licence | File |
|---|---|---|
| Manrope | SIL Open Font License 1.1 | `data/fonts/OFL-Manrope.txt` |
| JetBrains Mono | SIL Open Font License 1.1 | `data/fonts/OFL-JetBrainsMono.txt` |
| Space Grotesk | SIL Open Font License 1.1 | `data/fonts/OFL-SpaceGrotesk.txt` |
| Inter | SIL Open Font License 1.1 | `data/fonts/OFL-Inter.txt` |
| IBM Plex Sans | SIL Open Font License 1.1 | `data/fonts/OFL-IBMPlexSans.txt` |
| Plus Jakarta Sans | SIL Open Font License 1.1 | `data/fonts/OFL-PlusJakartaSans.txt` |
| Source Sans 3 | SIL Open Font License 1.1 | `data/fonts/OFL-SourceSans3.txt` |
| Material Symbols (subset) | Apache License 2.0 | `data/fonts/LICENSE-MaterialSymbols.txt` |
| Twemoji Country Flags (flag subset of Mozilla's Twemoji, `scripts/generate-flag-font.sh`) | Graphics CC-BY 4.0 (Twitter, Inc and contributors); font Apache License 2.0 | `data/fonts/LICENSE-TwemojiCountryFlags.txt` |

**Sign-in provider logos.** The sign-in screen draws the marks of Apple,
Facebook, GitHub, GitLab, Google and X (MSC2858's `twitter`) on single sign-on
buttons, from path data in [Simple Icons](https://simpleicons.org) 16.33.0,
released under **CC0-1.0**. The path strings are embedded in
[`qml/LoginScreen.qml`](../qml/LoginScreen.qml). The marks themselves are
trademarks of their owners and are used only to name the provider a button
signs in with; Simple Icons records no separate licence for these icons. Brand
guidelines: Apple <https://developer.apple.com/design/human-interface-guidelines/sign-in-with-apple>,
Facebook <https://about.meta.com/brand/resources/facebook/logo>,
GitHub <https://github.com/logos>,
GitLab <https://about.gitlab.com/handbook/marketing/corporate-marketing/brand-activation/trademark-guidelines/>,
Google <https://about.google/brand-resource-center/brand-elements/>,
X <https://about.x.com/en/who-we-are/brand-toolkit>. They are drawn in one
colour, the button's own ink, so they stay legible on every theme.

The application icon and logo are Lightning's own artwork, generated by
[`scripts/generate-logo-source.sh`](../scripts/generate-logo-source.sh) and
[`scripts/generate-icons.sh`](../scripts/generate-icons.sh).

The emoji catalogue (`data/emoji-catalog.tsv`) is derived from the Unicode
Consortium's emoji data (Unicode licence). It contains no emoji artwork —
glyphs come from the operating system's own emoji font.

## DeepFilterNet (microphone noise suppression)

Vendored in the source tree, compiled into the Rust bridge, statically linked.
It is what Settings -> Experimental -> DeepFilterNet runs on the outgoing call
microphone. Full provenance, file hashes and every local change:
[`third_party/deepfilternet/PROVENANCE.md`](../third_party/deepfilternet/PROVENANCE.md).

| | |
|---|---|
| What | libDF (crate `deep_filter`), the native Rust streaming inference of DeepFilterNet, by Hendrik Schröter |
| Version | upstream `main` at commit `d375b2d8309e0935d165700c91da9de862a99c31` (2024-10-17), from https://github.com/Rikorose/DeepFilterNet (newest release tag `v0.5.6` = `978576aa`; 89 commits older) |
| Code licence | **MIT OR Apache-2.0**, copyright 2021 Hendrik Schröter. Texts: `third_party/deepfilternet/LICENSE-MIT`, `LICENSE-APACHE` |
| What ships | `libDF/src/lib.rs` and `libDF/src/tract.rs` (modified: per-frame logging removed, adapted to tract 0.21.14 and ndarray 0.16) compiled into `lightning-matrix`; no Python, PyTorch or other DeepFilterNet component |
| Model | **DeepFilterNet3** (`models/DeepFilterNet3_onnx.tar.gz`, 7,983,136 bytes, sha256 `c94d91f70911001c946e0fabb4aa9adc37045f45a03b56008cb0c8244cb63616`), unmodified, embedded in the binary; never downloaded |
| Model licence | **MIT OR Apache-2.0**, explicitly: upstream commit `7b14b895` (2026-11-06) extended the README's grant to "all code and model weights in this repository". A build with `-DLIGHTNING_ENABLE_DEEPFILTERNET=OFF` contains neither the model nor the code. |

The crates.io packages this adds to the Rust bridge (all pinned in
[`rust/Cargo.lock`](../rust/Cargo.lock), none of them DeepFilterNet itself):

| Licence | Crates |
|---|---|
| MIT OR Apache-2.0 | tract-core, tract-data, tract-hir, tract-linalg, tract-nnef, tract-onnx, tract-onnx-opl, tract-pulse, tract-pulse-opl (all 0.21.14), ndarray 0.16.1, matrixmultiply 0.3.11, rawpointer 0.2.1, rustfft 6.4.1, primal-check 0.3.4, strength_reduce 0.2.4, transpose 0.2.3, num-complex 0.4.6, num-integer 0.1.47, half 2.4.1, ahash 0.8.12, const-random 0.1.18, const-random-macro 0.1.16, hashbrown 0.14.5, dlv-list 0.5.2, itertools 0.12.1, itertools 0.13.0, kstring 2.0.2, liquid 0.26.8, liquid-core 0.26.8, liquid-derive 0.26.8, liquid-lib 0.26.8, memmap2 0.9.11, minimal-lexical 0.2.1, paste 1.0.15, portable-atomic 1.15.0, portable-atomic-util 0.2.8, rand_distr 0.4.3, static_assertions 1.1.0, string-interner 0.15.0, tar 0.4.46, xattr 1.6.1, filetime 0.2.29, bit-set 0.5.3, bit-vec 0.6.3, downcast-rs 1.2.1, dyn-clone 1.0.20, dyn-hash 0.2.2 |
| BlueOak-1.0.0 OR MIT OR Apache-2.0 | anymap3 1.1.0 |
| MIT | realfft 3.5.0, rust-ini 0.21.3, ordered-multimap 0.7.3, derive-new 0.5.9, nom 7.1.3, scan_fmt 0.2.6, crunchy 0.2.4, doc-comment 0.3.4 |
| MIT AND (MIT OR Apache-2.0) | libm 0.2.11 (replaces the 0.2.16 the lock held: every tract 0.21 release pins `=0.2.11`) |
| Apache-2.0 | prost 0.11.9, prost-derive 0.11.9 |
| CC0-1.0 | tiny-keccak 2.0.2 |

Some of these never reach the binary: liquid, liquid-core, liquid-derive,
liquid-lib and kstring only template tract-linalg's assembly kernels at build
time, and prost-derive and derive-new are procedural macros.

## Services, not components

GIPHY and KLIPY are **external services** Lightning can talk to when the user
opens the GIF picker. No GIPHY or KLIPY SDK, library, or binary is included in
Lightning; the integration is plain HTTPS requests written in this repository.
See [`docs/privacy.md`](privacy.md).

## Packaging components

The Windows installers are produced with **WiX 3 / msitools** (MS-RL / LGPL) and
**NSIS** (zlib/libpng licence). Both are build-time tools; the NSIS-generated
uninstaller stub is the only NSIS-derived code that ships, which is the ordinary
and intended use of that installer.

## Corrections

If anything here is wrong, incomplete, or out of date, please report it to the
maintainer (<contact@lightning-matrix.org>) — misattributing third-party work is a
defect, not a detail.
