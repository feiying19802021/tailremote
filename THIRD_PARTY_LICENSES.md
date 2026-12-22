# Third-Party Licenses

TailRemote is licensed under the **GNU Affero General Public License v3.0 (AGPL-3.0)** (see [LICENSE](LICENSE)).

TailRemote links against, and on macOS and Windows **ships**, the following third-party open-source components:

| Component | Platform | License | Source |
|---|---|---|---|
| **Mbed TLS** | macOS, Windows | Apache-2.0 OR GPL-2.0-or-later | https://github.com/Mbed-TLS/mbedtls |
| **EasyTier** (`easytier-core`, `easytier-cli`) | macOS, Windows (bundled binaries) | LGPL-3.0 | https://github.com/EasyTier/EasyTier |
| **wintun** (`wintun.dll`) | Windows (bundled, used by EasyTier for its TUN adapter) | GPLv2 | https://git.zx2c4.com/wintun |
| **Packet.dll / WinDivert64.sys** | Windows (bundled with EasyTier for subnet-proxy / packet capture features) | see notices below | https://github.com/itm7/npcap · https://www.reqrypt.org/windivert.html |

### EasyTier / LGPL-3.0 Bundled-Binaries Notice

TailRemote ships the **unmodified** EasyTier binaries published by the upstream project for the
version pinned in [`shared/easytier/version.json`](shared/easytier/version.json); they are downloaded,
SHA-256 verified against that pin, and re-signed (never rebuilt or patched) during our release build.
`easytier-core` runs as a separate program that TailRemote starts over an OS process boundary and
queries through `easytier-cli`, so it is a distinguishable "work that uses the library" rather than a
combined work; the corresponding LGPL-3.0 source for every shipped version is the pinned upstream
tag, and its build recipe lives in this repository's CI. Under LGPL-3.0 §6 users keep the right to
modify or swap those binaries: replacing the files at their install paths (with a locally trusted
signature) is supported by design, and the upstream source is provided at the pinned tag. The full
license text is published at https://www.gnu.org/licenses/lgpl-3.0.txt and in the upstream repository.

> Note for release engineering: `WinDivert` (LGPL-3.0 user-mode library plus a separately licensed
> kernel driver with a non-commercial clause) and `Packet.dll` (Npcap-derived) are pulled in by the
> EasyTier Windows package for features TailRemote does not use. Confirm redistribution terms before
> shipping them, and drop them from the pin if they are not required - see
> `.thinkrail/context/TASK-easytier-transport.md`.

### Optional Runtime Downloads (Not Bundled)

- **Virtual Display Driver** (Windows, MIT, https://github.com/VirtualDrivers/Virtual-Display-Driver): optionally downloaded and installed on demand when the user enables virtual displays.

### Test & Benchmark Dependencies (Not Bundled in Releases)

- **WebRTC (`stasel/WebRTC` & `RTCAudioDeviceSupport`)** (macOS tests only, BSD-3-Clause, https://github.com/stasel/WebRTC): used solely by `MediaTransportTests` as a reference receiver (see [macos/Sources/RTCAudioDeviceSupport/LICENSE](macos/Sources/RTCAudioDeviceSupport/LICENSE)).

---

### Opus / RFC 6716 BSD-3-Clause License Notice

`shared/TailOpus.c` incorporates CELT reference tables and range-coding / bit-allocation algorithms derived from Opus / RFC 6716:

```text
Copyright 2001-2011 Xiph.Org, Skype Limited, Octasic,
                    Jean-Marc Valin, Timothy B. Terriberry,
                    CSIRO, Gregory Maxwell, Mark Borgerding,
                    Erik de Castro Lopo

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions
are met:

- Redistributions of source code must retain the above copyright
notice, this list of conditions and the following disclaimer.

- Redistributions in binary form must reproduce the above copyright
notice, this list of conditions and the following disclaimer in the
documentation and/or other materials provided with the distribution.

- Neither the name of Internet Society, IETF or IETF Trust, nor the
names of specific contributors, may be used to endorse or promote
products derived from this software without specific prior written
permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER
OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
```
