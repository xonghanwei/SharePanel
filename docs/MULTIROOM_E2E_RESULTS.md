# 多房间管理器实启测试记录

- 执行方式：`python3 tests/e2e/multiroom_e2e.py`（独立 SQLite 库与 29600/29602/29604/29612/29614 端口，不触碰生产 PostgreSQL 与 systemd 服务）
- MULTIROOM_E2E: 7 total, 7 PASS, 0 FAIL

| 用例 | 测试项 | 结果 | 证据 |
|---|---|---|---|
| RM-04 | 双房间单进程启动与双上联 | PASS | `READY legacy-player-port=0 rooms=2 [1002(room=1,client=29604,control=29602,uplink=1), 1003(room=2,client=29614,control=29612,uplink=1)] roomConfigs=0 monitor-web=0` |
| RM-04a | 上层识别 1002 提升上联 | PASS | `{"alias": "player-gs-mgmt", "clientRoleId": 2, "clientRoleName": "管理端", "dispatchToken": "player-gs-token", "error": "", "groupId": 1002, "groupServerHost": "127.0.0.1", "groupServerPort": 29604, "guid": "guid-player-gs-mgmt", "kind": "group.auth.resp", "name": "player-gs-mgmt", "ok": true, "primary": false, "requestId": 201}` |
| RM-04b | 上层识别 1003 提升上联 | PASS | `{"alias": "player-gs-mgmt-1003", "clientRoleId": 2, "clientRoleName": "管理端", "dispatchToken": "player-gs-token", "error": "", "groupId": 1003, "groupServerHost": "127.0.0.1", "groupServerPort": 29614, "guid": "guid-player-gs-mgmt-1003", "kind": "group.auth.resp", "name": "player-gs-mgmt-1003", "ok": true, "primary": false, "requestId": 202}` |
| RM-03 | 房间端口与跨组控制隔离 | PASS | `{"1002_ok": true, "1003_ok": true, "cross_1003": "device address does not resolve to a primary player in this group", "cross_1002": "device address does not resolve to a primary player in this group"}` |
| PS-08 | 跨房间状态查询隔离 | PASS | `{"1002": [1002, 1, "guid-primary-player"], "1003": [1003, 2, "guid-primary-player-1003"]}` |
| RG-01 | 双房间 16 张 AV 卡片全量仲裁 | PASS | `32/32 ok` |
| RM-05 | 逆序优雅退出与上层摘除 | PASS | `exit=75 offline-notices=2` |
