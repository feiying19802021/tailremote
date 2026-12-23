# EasyTier networking (macOS & Windows hosts)

TailRemote streams to any browser over an [EasyTier](https://easytier.cn) mesh or over your LAN.
The EasyTier node binaries are **bundled inside TailRemote** - you never install EasyTier yourself
on the machine that is being controlled.

- **Host side (controlled machine):** TailRemote ships `easytier-core` / `easytier-cli`
  (pinned version and hash in [`shared/easytier/version.json`](../shared/easytier/version.json))
  and starts them through its own privileged service, so the mesh is up before you sign in.
- **Viewing side (browser device):** that device has to be in the same EasyTier network. On a
  desktop/laptop install the [EasyTier GUI or CLI](https://easytier.cn/en/guide/installation.html);
  another TailRemote host already is. Then open the link/QR in any browser - no TailRemote viewer
  app is needed.
- **Same Wi-Fi / intranet?** Skip the mesh entirely with **LAN / Direct** mode
  (`http://<lan-ip>:7444/t/<token>`); it needs no EasyTier on the viewing device but will not work
  over cellular.

## Two ways to configure the mesh

Pick one in the app under **EasyTier** (or with the CLI, see below).

### 1. Config server (centrally managed)

Enter your config server URL, including its token:

```text
udp://config.example.com:22020/<token>       # or tcp://, ws://, wss://
```

The server then owns the network parameters - network name/secret, which peers to dial, your
virtual IPv4, MTU, ACLs - and keeps them in sync across every machine in the network. TailRemote
displays the pushed values read-only. Self-hosting is one container:

```bash
docker run -d --name easytier-web \
  -p 22020:22020/udp -p 11211:11211 -p 8000:8000 \
  -v easytier-web:/var/lib/easytier \
  easytier/easytier:latest
```

`easytier-web-embed` serves the web console on `:8000` (its API is on `:11211`, the config-server
protocol on `:22020/udp`). If you expose it as `wss://`, put a TLS reverse proxy in front and use
`wss://` in TailRemote's config-server field.

### 2. Manual (peer list + network name + network secret)

| Field | Example | Notes |
| :--- | :--- | :--- |
| Nodes (peers) | `tcp://203.0.113.5:11010`, `udp://home.example.com:11010` | Any reachable node in the network; bare `host:port` is treated as `tcp://`. Multiple entries raise availability. |
| Network name | `my-home` | Must match on every node. Pick something unlikely to collide. |
| Network secret | `correct-horse-battery` | Must match on every node. Stored in a user-owned `0600` file beside `settings.json` (macOS) or an ACL-protected sidecar (Windows), and passed to the node as an environment value - never in plain settings or in argv. The config-server token is kept the same way. |
| Virtual IPv4 | `10.126.126.41` | Auto-assigned **stably** from the machine ID inside your subnet, so the QR code/link survives restarts. Editable. |
| Subnet | `10.126.126.0/24` | The range the address is picked from, and the WebRTC/HTTP allowlist base. |

A public/shared node (or a plain `easytier-core --network-name … --network-secret …` box on a VPS)
is enough to introduce the peers; after that TailRemote's traffic is peer-to-peer wherever NAT
traversal succeeds, and relayed through that node where it does not.

## What the viewer opens

```text
http://10.126.126.41:7443/t/<token>
```

- The **overlay listener** is bound to the host's virtual IPv4 only - it is not reachable from your
  LAN, and the LAN/Direct listener stays separate on `:7444`.
- A request is accepted only if its source address is a **current EasyTier peer** of the host and it
  carries the pairing token (same 6-character token flow as Direct mode). EasyTier already encrypts
  the tunnel end to end, so the overlay listener speaks plain HTTP: the browser labels the page
  "Not secure", and browsers restrict a few secure-context extras (clipboard write, viewer
  microphone) on plain HTTP, exactly as in Direct mode.
- WebRTC media uses the virtual address as its only ICE candidate, so `tcp:7443` **and** UDP through
  the mesh must be allowed; if the picture stalls at *checking*, check the host firewall and any
  EasyTier ACLs.
- Two identity routes (`GET /` and `GET /api/control-state`) answer on the mesh **without** a passcode
  so TailRemote hosts can find each other, but the LAN payload (`/api/device`'s `lan` list - every
  physical NIC and its MAC, used to seed Wake-on-LAN) is only sent to an address that has proven the
  share passcode, and stays trusted for 30 days after that. So the first remote-control visit to a
  machine is what teaches your host its MAC; before that, wake is unavailable for it rather than
  silently mapping your office network for any node that guesses the virtual IP.

## Diagnostics

`tailremote status` prints the EasyTier section (mode, config server, network name, own virtual
address, and every peer with cost / latency / loss / tunnel type). Deeper checks:

```bash
easytier-cli peer            # peer list; cost "p2p" = direct, a node name = relayed
easytier-cli route           # which next-hop each virtual network goes through
easytier-cli stun            # NAT type and hole-punching behaviour
easytier-cli stats           # throughput/latency counters
```

- **Relay dot in the viewer / `Connection: relayed`:** the two nodes could not punch through, so
  traffic is going through a peer. `easytier-cli stun` plus UPnP/port-forward for `11010/tcp+udp`
  usually fixes it.
- **Nothing in the peer list:** the network name/secret must match exactly, and every node must be
  able to reach at least one peer.
- **Listener port busy:** a second `easytier-core` on the same machine exits when `11010` is taken;
  TailRemote reports it as a configuration error instead of retrying forever.
- **"EasyTier binary is missing or not trusted":** the host only runs bundled tools whose code
  signature matches its own Developer ID team, so an ad-hoc/unsigned local build refuses to start the
  overlay. That is deliberate - the tools are execed by a root service. To exercise the overlay in a
  local build, the machine's administrator opts in with
  `sudo mkdir -p /etc/tailremote && sudo touch /etc/tailremote/allow-unsigned-easytier`; release
  builds never need it, and the file is only honoured when it exists on the machine (never from the app).
- **Wake-on-LAN button does nothing for a remote viewer:** wake is issued by the controlled machine
  itself (its own panel or `tailremote wake`), never by a browser on the mesh or on the LAN; a remote
  request gets `wake-relay-unavailable`. Cross-host wake stays a deferral - see the roadmap note above.
- **Sleep/wake:** TailRemote restarts the node after wake, because a resumed TUN interface can stay
  half-configured.

## Ports and sizes

| Direction | Port | Purpose |
| :--- | :--- | :--- |
| host ↔ peer | `11010/tcp` + `11010/udp` | EasyTier listeners (NAT traversal, relay) |
| viewer → host | `7443/tcp` on the **virtual** IPv4 | web UI + signaling |
| viewer → host | ephemeral UDP inside the mesh | WebRTC media |
| viewer → host | `7444/tcp` (LAN / Direct only) | LAN fallback |

The EasyTier binaries add roughly 30 MB of bundled third-party code per platform
uncompressed (`easytier-core` + `easytier-cli`, about 35 MB on Windows with the TUN drivers);
TailRemote's own binary stays well under its 500 KB budget, and every release build prints both
lines in its size ledger.
