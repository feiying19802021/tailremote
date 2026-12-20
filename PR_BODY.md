## What

Adds **EasyTier** as a third first-class access path on macOS, peer to Tailscale and Direct (LAN/VPN):

- New Hub tab **Tailscale · EasyTier · LAN/VPN** with a native EasyTier card (on/off master toggle + editable config-server field; locked while the network is running)
- Hosted `easytier-core` (bundled v2.6.4, sha256-pinned by `scripts/fetch-easytier-macos.sh`) running inside the existing **privileged daemon**, with desired-state persistence, orphan reaping, escalating KeepAlive backoff
- `tailremote easytier on|off|status` CLI (config server URL has **no built-in default** and is required to enable)
- Hub **peer discovery** across the EasyTier network via a network-wide derived share token
- Viewer attribution: EasyTier peers that reach the Direct-signaling port are identified (name / path p2p-relay / latency) in sessions & Hub

## How

EasyTier has no Serve/MagicDNS analogue, so signaling **reuses the Direct Network token pipeline** on the same port. `ETAccess` (counterpart of `TSAccess`) only *observes* the core via `easytier-cli -o json` — network name/secret are delivered by the operator's config server and never handled or stored by TailRemote.

Share token = `Crockford6(SHA-256("tailremote/easytier/<network_name>/<network_secret>")[0:30bit])` — deterministic per network, pure function, cross-platform (Python reference implementation matches). Existing `/t/<token>` bootstrap, QR links, rate limiting and constant-time comparison all apply unchanged.

## Toggle semantics (explicit)

- **Direct Network toggle is the master switch for the streaming listener** (7444). Turning it off stops LAN *and* VPN (EasyTier) streaming; the EasyTier token never starts or keeps a listener alive by itself.
- **EasyTier toggle is the network master switch**: off ⇒ the daemon stops `easytier-core` and clears desired state (never reconnects to the config server).

## Security notes

- EasyTier control socket (app → root daemon) authenticates every peer with the upstream `authenticatedTailRemotePeerUID` model (code-signing DR + console-UID), same as HID events
- Status payload exposes virtual IPs/hostnames/paths only — never the network secret; the derived token alone grants access and is rate-limited per IP
- `/api/easytier` is loopback-only and inherits the per-boot local capability key
- Bundled binaries are checksum-pinned and codesigned before the bundle

## Tests

- New `ETAccessTests`: node/peer JSON parsing (incl. `ipv4_addr` CIDR normalization), share-token derivation & Direct short-token compatibility, link/viewer matching incl. same-device 409, launch-argument contract
- Live end-to-end verified on Intel macOS (host + multi-site EasyTier network): discovery, `/t/<derived-token>` bootstrap, offers, sessions, TUN hosting via the daemon, kill/reap/restart paths

## Known limitations / follow-ups

- macOS only in this PR; the Linux `deriveShareToken` + token auth port will follow
- EasyTier signaling stays plain HTTP + token (DTLS/SRTP media encryption as with Direct)
- Overlapping proxy subnets between sites (two LANs both `10.0.0.0/24`) was found & fixed on the network side; documented in `docs/DESIGN-easytier.md` as an operational caveat

<sub>merged current main (v2.3.2, incl. cbdcbff same-device semantics and the console-UID trust model) — resolved in `b32392b`; includes a `MainActor.assumeIsolated` shim in `HubViewModel` for older Swift toolchains (6.0.x) that lack dynamic actor isolation.</sub>
