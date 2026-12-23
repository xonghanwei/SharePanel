# 音视频管理服务器升级实启测试记录

- 执行方式：`python3 tests/e2e/av_management_e2e.py`（独立 SQLite 库与 29700-29714 端口）
- AV_MANAGEMENT_E2E: 16 total, 16 PASS, 0 FAIL

| 用例 | 测试项 | 结果 | 证据 |
|---|---|---|---|
| FM-01 | 房间媒体目录与三类子目录 | PASS | `room-1-1002 and room-2-1003 layouts` |
| LR-01 | 服务本地自动启动分播副本并上线 | PASS | `local replica config + online status` |
| FM-02 | 房间视频文件推送至主播并校验 SHA256 | PASS | `{"resp": {"category": "视频", "error": "", "groupId": 1002, "kind": "file.command.resp", "ok": true, "op": "push", "path": "demo.bin", "requestId": "e2e-push", "roomId": 1, "targetGuid": "guid-primary-player", "transferId": "e51992c5e76c411ab69394d0877c445b"}, "sha256": "509592144336b9f721eea843e3108c15a5f435ae8f064372a21d9f531e86b9d1", "arrived": true}` |
| FM-03 | 从主播拉取音频至房间 incoming 并校验 | PASS | `{"resp": {"category": "音频", "error": "", "groupId": 1002, "kind": "file.command.resp", "ok": true, "op": "pull", "path": "audio.bin", "requestId": "e2e-pull", "roomId": 1, "targetGuid": "guid-primary-player", "transferId": "c576d2c4dc964c109c5f176d41feed49"}, "sha256": "9e4fe29f0ab808db4f61cfa7504774b9aae8e36bf3b53882c8e44da3cef2e63e", "arrived": true}` |
| FM-04 | 房间本地媒体列表 | PASS | `["demo.bin"]` |
| FM-05 | 路径穿越/非法类别/跨房间文件隔离 | PASS | `{"traversal": "invalid relative path", "category": "category must be one of 音频/视频/灯光", "cross_room": "target player is not online in this room"}` |
| FM-06 | 远端播放器目录列举 | PASS | `{"category": "音频", "entries": [{"path": "audio.bin", "size": 57344}], "error": "", "groupId": 1002, "kind": "file.command.resp", "ok": true, "op": "list", "path": "", "requestId": "e2e-list", "roomId": 1, "targetGuid": "guid-primary-player"}` |
| FV-01 | 监控电视墙 HTML 网格页面 | PASS | `status=200 bytes=3968` |
| FV-02 | 电视墙 /api/rooms 房间清单 | PASS | `[1002, 1003]` |
| FV-03 | 主播真实帧上报与 /api/frame JPEG | PASS | `status=200 ctype=image/jpeg bytes=4889` |
| FV-04 | WebSocket /ws/monitor 握手与心跳 | PASS | `handshake=1 answer=b'\x81\x04pong'` |
| FM-07 | 电视墙 /api/file-command 文件列表 | PASS | `{"category": "视频", "entries": [{"dir": false, "path": "demo.bin", "size": 118787}], "error": "", "groupId": 1002, "kind": "file.command.resp", "ok": true, "op": "list-local", "path": "", "roomId": 1}` |
| LR-02 | 本地分播副本出现在房间状态视图 | PASS | `["guid-local-replica-1002", "guid-primary-player", "guid-replica-1"]` |
| LR-03 | 本地分播副本独立日志与上线记录 | PASS | `[player] STATE guid=guid-local-replica-1002 ready=1 group=1002 primary=0 failure=None error= | [player] DISPATCH guid=guid-local-replica-1002 host=127.0.0.1 port=29704 token=player-gs-token | ` |
| RL-01 | 配置文件限额与电视墙状态视图一致 | PASS | `{"maxRooms": 8, "maxReplicasPerRoom": 2, "replicaCount": 2}` |
| RL-02 | 第 3 个独立分播端按配置上限被拒绝 | PASS | `{"rejected": true, "members": ["guid-local-replica-1002", "guid-primary-player", "guid-replica-1"], "replicaCount": 2, "maxReplicas": 2}` |
