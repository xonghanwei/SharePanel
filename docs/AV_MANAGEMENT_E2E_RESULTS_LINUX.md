# 音视频管理服务器升级实启测试记录

- 执行方式：`python3 tests/e2e/av_management_e2e.py`（独立 SQLite 库与 29700-29714 端口）
- AV_MANAGEMENT_E2E: 24 total, 24 PASS, 0 FAIL

| 用例 | 测试项 | 结果 | 证据 |
|---|---|---|---|
| FM-01 | 房间媒体目录与三类子目录 | PASS | `room-1-1002 and room-2-1003 layouts` |
| LR-01 | 服务本地自动启动分播副本并上线 | PASS | `local replica config + online status` |
| FM-02 | 房间视频文件推送至主播并校验 SHA256 | PASS | `{"resp": {"category": "视频", "error": "", "groupId": 1002, "kind": "file.command.resp", "ok": true, "op": "push", "path": "demo.bin", "requestId": "e2e-push", "roomId": 1, "targetGuid": "guid-primary-player", "transferId": "df080c7dc13247d9a20f0edf2c1a30ae"}, "sha256": "509592144336b9f721eea843e3108c15a5f435ae8f064372a21d9f531e86b9d1", "arrived": true}` |
| FM-03 | 从主播拉取音频至房间 incoming 并校验 | PASS | `{"resp": {"category": "音频", "error": "", "groupId": 1002, "kind": "file.command.resp", "ok": true, "op": "pull", "path": "audio.bin", "requestId": "e2e-pull", "roomId": 1, "targetGuid": "guid-primary-player", "transferId": "131df16cfc9748ecb9d343dcd2472233"}, "sha256": "9e4fe29f0ab808db4f61cfa7504774b9aae8e36bf3b53882c8e44da3cef2e63e", "arrived": true}` |
| FM-04 | 房间本地媒体列表 | PASS | `["demo.bin"]` |
| FM-05 | 路径穿越/非法类别/跨房间文件隔离 | PASS | `{"traversal": "invalid relative path", "category": "category must be one of 音频/视频/灯光", "cross_room": "target player is not online in this room"}` |
| FM-06 | 远端播放器目录列举 | PASS | `{"category": "音频", "entries": [{"path": "audio.bin", "size": 57344}], "error": "", "groupId": 1002, "kind": "file.command.resp", "ok": true, "op": "list", "path": "", "requestId": "e2e-list", "roomId": 1, "targetGuid": "guid-primary-player"}` |
| FV-01 | 监控电视墙 HTML 网格页面 | PASS | `status=200 bytes=13867` |
| FV-02 | 电视墙 /api/rooms 房间清单 | PASS | `[1002, 1003]` |
| FV-03 | 主播真实帧上报与 /api/frame JPEG | PASS | `status=200 ctype=image/jpeg bytes=20237` |
| FV-04 | WebSocket /ws/monitor 握手与心跳 | PASS | `handshake=1 answer=b'\x81\x04pong'` |
| FV-05 | 全房间在线播放器状态卡画面与文字 | PASS | `{"frameGuids": ["guid-local-replica-1002", "guid-primary-player", "guid-replica-1"], "jpegSizes": {"guid-local-replica-1002": [200, "image/jpeg", 21802], "guid-primary-player": [200, "image/jpeg", 20237], "guid-replica-1": [200, "image/jpeg", 20237]}}` |
| FM-07 | 电视墙 /api/file-command 文件列表 | PASS | `{"category": "视频", "entries": [{"dir": false, "path": "demo.bin", "size": 118787}], "error": "", "groupId": 1002, "kind": "file.command.resp", "ok": true, "op": "list-local", "path": "", "roomId": 1}` |
| LR-02 | 本地分播副本出现在房间状态视图 | PASS | `["guid-local-replica-1002", "guid-primary-player", "guid-replica-1"]` |
| LR-03 | 本地分播副本独立日志与上线记录 | PASS | `al-replica-1002 ready=1 group=1002 primary=0 failure=None error= | [player] DISPATCH guid=guid-local-replica-1002 host=127.0.0.1 port=29704 token=player-gs-token | [player] FRAME guid=guid-local-replica-1002 mode=status-card first-frame-sent=1 | ` |
| RL-01 | 配置文件限额与电视墙状态视图一致 | PASS | `{"maxRooms": 8, "maxReplicasPerRoom": 2, "replicaCount": 2}` |
| RL-02 | 第 3 个独立分播端按配置上限被拒绝 | PASS | `{"rejected": true, "members": ["guid-local-replica-1002", "guid-primary-player", "guid-replica-1"], "replicaCount": 2, "maxReplicas": 2}` |
| UI-01 | Web 管理平台页面布局与接口 | PASS | `{"status": 200, "bytes": 13867, "missing": []}` |
| UI-02 | Web 页面控制命令下发到全房间播放器 | PASS | `{"ack": {"cardId": "av.cmd.volume", "error": "", "groupId": 1002, "kind": "group.command.ack", "ok": true, "replies": [], "schemaVersion": 1, "seq": 800001}, "avValues": [66, 66, 66]}` |
| UI-03 | 运行日志环形缓冲与 Web 查询 | PASS | `{"count": 14, "hasCommand": true, "latest": "group=1002 group-ack seq=800001 ok=1 replies=4 error="}` |
| UI-04 | Web 素材上传写入房间视频目录 | PASS | `{"resp": {"category": "视频", "groupId": 1002, "ok": true, "path": "ui-upload.bin", "size": 82}, "files": ["demo.bin", "ui-upload.bin"]}` |
| UI-05 | Qt Widgets 桌面 UI 与 Web 同时可用 | PASS | `{"returncode": 0, "line": "UI_READY host=127.0.0.1 port=29710 requests=11 rooms=2 players=3 web-port=0 web-ws-port=0 web-requests=0"}` |
| UI-06 | Web 页面 WebSocket 端口与监听一致 | PASS | `{"port": 29711, "marker": true, "handshake": true}` |
| UI-07 | player-management-ui 同时启动内嵌 Web 与桌面界面 | PASS | `{"running": true, "htmlBytes": 13867, "rooms": [1002, 1003], "ws": true, "wsMarker": true}` |
