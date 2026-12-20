# EasyTier 接入设计（ETAccess）

分支：`feat/easytier-integration`
状态：模块骨架已落地（`macos/Sources/TailRemote/ETAccess.swift`），JSON 结构已在真实网络验证（2026-12-19，EasyTier v2.6.4 macos-x86_64）。

## 部署模型（与 Tailscale 一致：外部预置，TailRemote 只观测）

Host 侧 easytier-core 由运维预置，仅两条参数：

```
# Linux (systemd)
ExecStart=/opt/easytier/easytier-core --hostname <id> --config-server tcp://<config-host>:8002/<user>

# macOS: 由现有特权 LaunchDaemon 以相同参数启动（TUN 需要 root）
```

网络名/密钥、入口节点（`tcp://<entry-host>:11010`）、`dhcp=true`、监听端口全部由
config-server 下发，TailRemote **不处理任何组网凭据**。

## 实测结论（对自有 config-server 真实连接）

| 事项 | 结果 |
|---|---|
| 连接 config-server | ✅ 自动 secure tunnel（Noise）握手 |
| 握手耗时 | ⚠️ 约 5~20s；期间 `easytier-cli` 报 `no running instances found`（按瞬时错误处理，复用 TailnetRecoveryController 的退避节奏） |
| 虚拟 IP | `node info` 的 `ipv4_addr`；`--no-tun` 时为空 → 需要 TUN 模式（对应 TSAccess 的 `tunRequired`） |
| peer 可见性 | 无 TUN 也能看到 peer 控制面信息（本测试即 `--no-tun`） |

### `easytier-cli -o json node info`（节选）

```json
{
  "peer_id": 4013995673,
  "ipv4_addr": "",            // TUN 模式时为 10.10.10.x
  "hostname": "tailremote-test-mac",
  "inst_id": "e310ed4d-...",
  "version": "2.6.4-8428a89d",
  "listeners": ["tcp://0.0.0.0:11010", "udp://0.0.0.0:11010", "wg://0.0.0.0:11011"]
}
```

### `easytier-cli -o json peer`（节选）

```json
[
  {
    "id": "3763624618",
    "hostname": "tpe304s",
    "ipv4": "10.10.10.1",
    "cidr": "10.10.10.1/24",
    "cost": "p2p",            // Local | p2p | relay
    "lat_ms": "0.72",         // 未测时为 "-"
    "tunnel_proto": "tcp",    // 本端建链协议
    "nat_type": "PortRestricted",
    "version": "2.6.4-8428a89d"
  }
]
```

## 与 Tailscale 模块的职责映射

| TSAccess 职责 | ETAccess 对应 |
|---|---|
| 可执行发现（Tailscale.app/brew） | `/opt/easytier/easytier-cli`、`/usr/local/bin`、`/opt/homebrew/bin` |
| `status --json`（BackendState/Self/Peer） | `node info` + `peer`（≥2.2.5 才有 `-o json`，锁定最低版本 2.2.5，实测 2.6.4） |
| Serve --https=7443 + MagicDNS 证书 | **无对应物** → 复用 DirectNetwork 管线：HTTP + 短 token，监听绑定 easytier 接口 IP |
| x-forwarded-for → peer 识别 | socket clientIP == peer `ipv4` 直接匹配 |
| hostIPs → `tailrtc_handle_offer` | `ipv4_addr` → 同一接口注入，tailrtc C 层零改动；`tailrtc_set_tailscale_only(direct?0:1)` 语义兼容 |
| CurAddr/Relay → networkPath | `cost`: p2p→`direct`，relay→`relay` |
| TailnetRecoveryController | 原样复用（sync 闭包泛化） |

## 实施计划

1. **P0（已完成）**：`ETAccess` 封装（发现/状态/peer/Link）+ 解析单测
2. **P1（已完成）**：`HostController.easytier` 接入；Direct 管线双 token 鉴权（用户 token ∷ 网络共享 token）；
   Hub 合并 easytier peers（`et-` 前缀）；`/t/<token>` 引导 + `/api/device` 探测
3. **P2（已完成）**：macOS 特权 daemon 托管 easytier-core；`tailremote easytier on|off|status` CLI；
   网络共享 token 派生；Hub 发现端口走 `easytierHost.peerPort`

### P2 架构：daemon 托管（macOS）

```
GUI app ──POST /api/easytier──▶ HostController.easytierHost (settings.json "easytierHost")
   │ onEasyTierHostChanged
   ▼
EasyTierControl ──unix /var/run/tailremote/easytier.sock──▶ TailRemote --daemon (root)
                                                             │ spawn + KeepAlive(5s)
                                                             ▼
                                            easytier-core --hostname <id> --config-server <url>
                                            (desired 持久化: /var/db/tailremote/easytier.json, 0600)
```

- 控制 socket 复用与 input.sock 相同的代码签名互信（designated requirement）
- daemon 重启后自动从 desired 文件恢复 core（RunAtLoad + autostartDesired）
- `ensureRunning` 幂等；App 侧 30s 刷新顺带调用，掉线自愈

### 网络共享 token（跨端可移植的纯函数）

```
token = Crockford32( SHA-256("tailremote/easytier/" + network_name + "/" + network_secret )[0:30bit] )  → 6 字符
```

- 输入来自 config-server 下发（`node info` → config 字段），网络内所有节点派生同一值（此 token 亦从不出现在代码/测试/文档中）
- 与 Direct 6 位短 token 体系完全兼容（/t/、QR、归一化）
- **Direct Network 开关是 7444 串流服务的总闸**：关闭后 LAN 与 VPN（easytier 虚网）同时停止服务；
  EasyTier hosting 只让同一端口额外接受派生 token 作为第二凭据，绝不会自行拉起监听
- config-server 地址无内置默认值（运营者自配）；开启 hosting 前必须非空，否则 400 拒绝
- 实测教训：两个站点 LAN 同为 10.0.0.0/24 时，peer 的 subnet 代理路由会劫持本机 LAN（手机回程失联）。已由网络侧整改（隧道/站点网段去重叠）；`--bind-device` 只保护 connector，不阻止路由注入，不作为契约参数

## CLI

```console
$ tailremote easytier on [--server URL] [--hostname NAME] [--port N]
$ tailremote easytier off
$ tailremote easytier status
```

## 风险与约束

- CLI JSON 字段随版本变动 → 宽容解析（JSONObject 辅助），锁定 easytier ≥ 2.2.5
- TUN 需要 root → 走已有 LaunchDaemon；未开 TUN 时给出 tunRequired 类错误文案
- 无设备身份体系（单层 network secret 由 server 保管）→ 应用层 token 必须保留，7443/直连端口不可裸绑 0.0.0.0
- MTU（默认 1380/1360 加密）与 tailrtc BWE：无需特殊处理，弱网由现有拥塞控制兜底

### macOS 托管实测（2026-12-19，本机 Intel）

- CLI `easytier on` → daemon spawn core（root TUN）→ 拿到 `10.10.10.2`，7 peers 全部 direct
- 发现 bug 并修复：TUN 模式 `ipv4_addr` 带 `/24` 后缀 → self 归一化为裸 IP（否则 viewer 匹配/self 过滤失效）
- 新 daemon 启动自动从 `/var/db/tailremote/easytier.json`(0600) 恢复 core ✅

### GUI 安装版全链路实测（2026-12-19）

- 安装 /Applications + LaunchDaemon → App 启动自动 ensureRunning → core TUN `10.10.10.2`
- 修复：launchd 无 HOME → easytier-core 无法解析 machine-id 直接退出（daemon 注入 root 环境）；KeepAlive 退避升级为 5s→60s
- 服务端鉴权实测：/t/<derived-token> 装 cookie、错误 token 拒、/api/device 探针通、/api/status 含 easytier 块
- token 派生跨实现一致（Python hashlib 参考实现与 Swift CryptoKit 对同一输入产出同一 token）
