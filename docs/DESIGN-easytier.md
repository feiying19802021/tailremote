# EasyTier 接入设计（ETAccess）

分支：`feat/easytier-integration`
状态：模块骨架已落地（`macos/Sources/TailRemote/ETAccess.swift`），JSON 结构已在真实网络验证（2026-12-19，EasyTier v2.6.4 macos-x86_64）。

## 部署模型（与 Tailscale 一致：外部预置，TailRemote 只观测）

Host 侧 easytier-core 由运维预置，仅两条参数：

```
# Linux (systemd)
ExecStart=/opt/easytier/easytier-core --hostname <id> --config-server tcp://et.eweicloud.com:8002/user

# macOS: 由现有特权 LaunchDaemon 以相同参数启动（TUN 需要 root）
```

网络名/密钥、入口节点（`tcp://et.eweicloud.com:11010`）、`dhcp=true`、监听端口全部由
config-server 下发，TailRemote **不处理任何组网凭据**。

## 实测结论（对 et.eweicloud.com:8002/user 真实连接）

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

1. **P0（本分支第一步）**：`ETAccess` 封装（发现/状态/peer/Link）+ 单测解析真实 JSON
2. **P1**：接入 `HostController`：`access` 泛化为 `AccessMode { tailnet | easytier | direct }`；
   EasyTier 模式走 Direct 的 token 鉴权管线，监听 et 接口 IP；Hub UI peer 列表合并来源
3. **P2**：macOS 特权 daemon 托管 `easytier-core` 生命周期（参数即上文两条），
   设置页只暴露 `configServer`（默认 `tcp://et.eweicloud.com:8002/user`）与 `hostname`（默认设备名）

## 风险与约束

- CLI JSON 字段随版本变动 → 宽容解析（JSONObject 辅助），锁定 easytier ≥ 2.2.5
- TUN 需要 root → 走已有 LaunchDaemon；未开 TUN 时给出 tunRequired 类错误文案
- 无设备身份体系（单层 network secret 由 server 保管）→ 应用层 token 必须保留，7443/直连端口不可裸绑 0.0.0.0
- MTU（默认 1380/1360 加密）与 tailrtc BWE：无需特殊处理，弱网由现有拥塞控制兜底
