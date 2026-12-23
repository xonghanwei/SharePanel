# 利用主播与分播测试 FileServer 文件推送与拉取

- 执行主机：`192.168.1.13`（Linux 生产环境，在线 1 主 + 2 分播）
- 在线播放器：`guid-primary-player`（主播）、`guid-replica-1`（分播）、`guid-replica-2`（本地托管分播）
- 真实媒体目录：
  - 主播：`/home/xong/.local/share/SharePanel/sharepanel-player/player-media/guid-primary-player`
  - 分播：`/home/xong/.local/share/SharePanel/sharepanel-player/player-media/guid-replica-1`
  - 托管分播：`/home/xong/spgs-data/media/room-1-1002/replica-player`
  - 房间媒体根：`/home/xong/spgs-data/media/room-1-1002/{音频,视频,灯光,incoming}`
- 文件完整性：逐文件 SHA-256 校验，全部一致；测试结束后已清理测试文件与临时进程，生产服务保持在线。

---

## 链路 A：房间管理端 `file.command`（SDK `FileTransferService` over 分组会话）

控制口：`127.0.0.1:19602`，房间 1002，媒体类别 `视频` / `音频`。

| 用例 | 方向 | 目标 | 文件 / 大小 | 结果 | SHA-256（前 16 位） |
|---|---|---|---|---|---|
| A-PUSH-1 | 房间 `视频/` → 主播媒体目录 | `guid-primary-player` | `av-push-test.bin` / 32794 B | PASS | `d0595ae41b4cf477` |
| A-PUSH-2 | 房间 `视频/` → 分播媒体目录 | `guid-replica-1` | `av-push-test.bin` / 32794 B | PASS | `d0595ae41b4cf477` |
| A-PUSH-3 | 房间 `视频/` → 托管分播媒体目录 | `guid-replica-2` | `av-push-test.bin` / 32794 B | PASS | `d0595ae41b4cf477` |
| A-PULL-1 | 主播媒体 `音频/` → 房间 `incoming/音频/` | `guid-primary-player` | `av-pull-primary.bin` | PASS | 源/目的一致 |
| A-PULL-2 | 分播媒体 `音频/` → 房间 `incoming/音频/` | `guid-replica-1` | `av-pull-replica.bin` | PASS | 源/目的一致 |

**小结：5/5 PASS。** 三路推送落盘 SHA-256 与房间源文件完全一致；两路拉取落盘与播放器源文件一致。
说明：托管分播 `guid-replica-2` 由 `LocalReplicaSupervisor` 托管，其 `mediaRoot` 为房间媒体目录下的 `replica-player/`，不是默认 AppData 目录。

---

## 链路 B：独立 `SHarePanelFileServer`（SDK `FileTransferService` over TCP）

为避免改动生产 FileServer（当前 `--discovery-port 0` 关闭发现），在 192.168.1.13 上临时启动隔离三节点集群（中心 + 主播 + 分播），主播/分播节点的 `--store-dir` 直接指向上述真实播放器媒体目录：

| 节点 | TCP / HTTP / UDP | store-dir |
|---|---|---|
| 中心FileServer | 19712 / 19713 / 19714 | `/home/xong/spgs-data/files-fs-test/central` |
| 主播-FileServer | 19715 / 19716 / 19717 | 主播真实媒体目录 |
| 分播-FileServer | 19718 / 19719 / 19720 | 分播真实媒体目录 |

通过中心节点 `POST /api/transfer`（`root: 0`）执行推送与拉取：

| 用例 | 方向 | 目标 | 文件 / 大小 | 结果 | SHA-256（前 16 位） |
|---|---|---|---|---|---|
| B-PUSH-1 | 中心 → 主播真实媒体目录 | `主播-FileServer` | `fs-push-to-players.bin` / 24592 B | PASS | `cb31ba076cbbb3db` |
| B-PUSH-2 | 中心 → 分播真实媒体目录 | `分播-FileServer` | `fs-push-to-players.bin` / 24592 B | PASS | `cb31ba076cbbb3db` |
| B-PULL-1 | 主播真实媒体目录 → 中心 `incoming/` | `主播-FileServer` | `fs-pull-from-guid-primary-player.bin` | PASS | `1c90de673cf1de0c` |
| B-PULL-2 | 分播真实媒体目录 → 中心 `incoming/` | `分播-FileServer` | `fs-pull-from-guid-replica-1.bin` | PASS | `ed97f30fe6c4d768` |

`/api/nodes` 返回 3 个在线节点；`/api/transfers` 返回 4 条 `state=done` 任务，无错误。

**Web 与桌面 UI 同步核对**：Windows 浏览器访问中心 Web `http://192.168.1.13:19713/`（67637 B，控制台标记齐全）；同时运行 `FileServerUI.exe --host 192.168.1.13 --port 19713 --self-test-ms 2500` 输出 `UI_READY ... requests=14 nodes=3 entries=2`，Web 与桌面 UI 看到同一批节点/文件/任务。

**小结：4/4 PASS。**

---

## 总计与生产状态

- 两条链路合计 **9/9 PASS**（5 项房间 `file.command` + 4 项 FileServer `/api/transfer`），全部 SHA-256 一致。
- 测试后已清理临时 FileServer 三节点、临时 UFW 放行规则、测试目录与测试文件；生产 `sharepanel-file-server`（19605/19606）、`sharepanel-player-group-server`（19602/19604/19610/19611）、`sharepanel-player-primary`、`sharepanel-player-replica-1`、`sharepanel-player-management-ui`（19710/19711）均 active。
