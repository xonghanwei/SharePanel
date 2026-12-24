# 服务器全模块回归测试结果

- 目标主机：`192.168.1.13`
- 执行时间：`2026-12-24 14:39:32`
- 总计：**45** 项，PASS **45**，FAIL **0**
- 用例定义与执行说明：`docs/SERVER_REGRESSION_MATRIX.md`
- 自动化脚本：`tests/e2e/server_full_regression.py`

| 用例 | 模块 | 测试项 | 结果 | 实际结果 / 证据 |
|---|---|---|---|---|
| GW-01 | GW | 网关管理平台内嵌分组服务器与端口就绪 | PASS | ports 19601/19601/18080 open |
| GW-02 | GW | 网关管理端提升注册与分发表 | PASS | {'alias': 'Smoke', 'clientRoleId': 3, 'clientRoleName': '终端', 'dispatchToken': 'gateway-gs-token', 'error': '', 'groupId': 1001, 'groupServerHost': '192.168.1.13', 'groupServerPort': 19601, 'guid': 'guid-smoke', 'kind': 'group.auth.resp', 'name': 'Smoke', 'ok': True, 'primary': False, 'requestId': 101} |
| GW-03 | GW | 网关账号鉴权 web-gateway | PASS | {'alias': 'SmokeWebProxy', 'clientRoleId': 2, 'clientRoleName': '管理端', 'dispatchToken': 'gateway-gs-token', 'error': '', 'groupId': 1001, 'groupServerHost': '192.168.1.13', 'groupServerPort': 19601, 'guid': 'smoke-web-proxy', 'kind': 'group.auth.resp', 'name': 'SmokeWebProxy', 'ok': True, 'primary': False, 'requestId': 101} |
| GW-04 | GW | 网关账号鉴权 smoke-client | PASS | {'alias': 'Smoke', 'clientRoleId': 3, 'clientRoleName': '终端', 'dispatchToken': 'gateway-gs-token', 'error': '', 'groupId': 1001, 'groupServerHost': '192.168.1.13', 'groupServerPort': 19601, 'guid': 'guid-smoke', 'kind': 'group.auth.resp', 'name': 'Smoke', 'ok': True, 'primary': False, 'requestId': 101} |
| GW-05 | GW | 网关终端加入分组 group.join.req | PASS | {'alias': 'Smoke', 'error': '', 'groupId': 1001, 'guid': 'guid-smoke', 'kind': 'group.join.resp', 'name': 'Smoke', 'ok': True, 'primary': False, 'requestId': 2, 'roleId': 3, 'roleName': '终端'} |
| GW-06 | GW | 网关错误 dispatchToken 拒绝加入 | PASS | {'error': 'invalid dispatch token', 'kind': 'group.join.resp', 'ok': False, 'requestId': 2} |
| GW-07 | GW | 网关错误密码拒绝鉴权 | PASS | {'error': 'invalid client account password', 'kind': 'group.auth.resp', 'ok': False, 'requestId': 101} |
| GW-08 | GW | 网关未知账号拒绝鉴权 | PASS | {'error': 'client account not found or disabled', 'kind': 'group.auth.resp', 'ok': False, 'requestId': 101} |
| GW-09 | GW | 网关 Web 管理端登录页 | PASS | HTTP 200 2330 bytes |
| GW-10 | GW | 同 GUID 重鉴权触发会话替换通知 | PASS | {'groupId': 1001, 'guid': 'guid-smoke', 'kind': 'group.session.replaced'} |
| AV-01 | AV | 播放器分组服务器进程与端口就绪 | PASS | ports 19604/19602 open |
| AV-02 | AV | 播放器管理端提升注册与分发表 | PASS | {'alias': 'player-primary', 'clientRoleId': 3, 'clientRoleName': '终端', 'dispatchToken': 'player-gs-token', 'error': '', 'groupId': 1002, 'groupServerHost': '192.168.1.13', 'groupServerPort': 19604, 'guid': 'guid-primary-player', 'kind': 'group.auth.resp', 'name': 'player-primary', 'ok': True, 'primary': True, 'requestId': 101} |
| AV-03 | AV | 播放域账号鉴权 player-gs-mgmt | PASS | {'alias': 'player-gs-mgmt', 'clientRoleId': 2, 'clientRoleName': '管理端', 'dispatchToken': 'player-gs-token', 'error': '', 'groupId': 1002, 'groupServerHost': '192.168.1.13', 'groupServerPort': 19604, 'guid': 'guid-player-gs-mgmt', 'kind': 'group.auth.resp', 'name': 'player-gs-mgmt', 'ok': True, 'primary': False, 'requestId': 101} |
| AV-04 | AV | 播放域账号鉴权 player-gs-term | PASS | {'alias': 'player-gs-term', 'clientRoleId': 3, 'clientRoleName': '终端', 'dispatchToken': 'player-gs-token', 'error': '', 'groupId': 1002, 'groupServerHost': '192.168.1.13', 'groupServerPort': 19604, 'guid': 'guid-player-gs-term', 'kind': 'group.auth.resp', 'name': 'player-gs-term', 'ok': True, 'primary': False, 'requestId': 101} |
| AV-05 | AV | 播放域账号鉴权 player-primary | PASS | {'alias': 'player-primary', 'clientRoleId': 3, 'clientRoleName': '终端', 'dispatchToken': 'player-gs-token', 'error': '', 'groupId': 1002, 'groupServerHost': '192.168.1.13', 'groupServerPort': 19604, 'guid': 'guid-primary-player', 'kind': 'group.auth.resp', 'name': 'player-primary', 'ok': True, 'primary': True, 'requestId': 101} |
| AV-06 | AV | 播放域账号鉴权 player-replica-1 | PASS | {'alias': 'player-replica-1', 'clientRoleId': 3, 'clientRoleName': '终端', 'dispatchToken': 'player-gs-token', 'error': '', 'groupId': 1002, 'groupServerHost': '192.168.1.13', 'groupServerPort': 19604, 'guid': 'guid-replica-1', 'kind': 'group.auth.resp', 'name': 'player-replica-1', 'ok': True, 'primary': False, 'requestId': 101} |
| AV-07 | AV | 播放域账号鉴权 player-replica-2 | PASS | {'alias': 'player-replica-2', 'clientRoleId': 3, 'clientRoleName': '终端', 'dispatchToken': 'player-gs-token', 'error': '', 'groupId': 1002, 'groupServerHost': '192.168.1.13', 'groupServerPort': 19604, 'guid': 'guid-replica-2', 'kind': 'group.auth.resp', 'name': 'player-replica-2', 'ok': True, 'primary': False, 'requestId': 101} |
| AV-08 | AV | 主播放器加入 1002 分组 | PASS | {'alias': 'player-primary', 'error': '', 'groupId': 1002, 'guid': 'guid-primary-player', 'kind': 'group.join.resp', 'name': 'player-primary', 'ok': True, 'primary': True, 'requestId': 2, 'roleId': 3, 'roleName': '终端'} |
| AV-09 | AV | 分播放器加入 1002 分组 | PASS | {'alias': 'player-replica-1', 'error': '', 'groupId': 1002, 'guid': 'guid-replica-1', 'kind': 'group.join.resp', 'name': 'player-replica-1', 'ok': True, 'primary': False, 'requestId': 2, 'roleId': 3, 'roleName': '终端'} |
| AV-10 | AV | 播放器错误 dispatchToken 拒绝加入 | PASS | {'error': 'invalid dispatch token', 'kind': 'group.join.resp', 'ok': False, 'requestId': 2} |
| AV-11 | AV | 未上联鉴权成员拒绝加入 | PASS | {'error': 'member was not dispatched by the server', 'kind': 'group.join.resp', 'ok': False, 'requestId': 2} |
| AV-12 | AV | 控制口合法命令仲裁 | PASS | {'cardId': 'av.cmd.play', 'error': '', 'groupId': 1002, 'kind': 'group.command.ack', 'ok': True, 'replies': [], 'schemaVersion': 1, 'seq': 401} |
| AV-13 | AV | 控制口非法参数拒绝 | PASS | {'cardId': '', 'error': 'speed value must be within 0.5..3.0', 'groupId': 1002, 'kind': 'group.command.ack', 'ok': False, 'replies': [], 'schemaVersion': 1, 'seq': 0} |
| AV-14 | AV | 跨组/非本组设备地址拒绝 | PASS | {'cardId': 'av.cmd.play', 'error': 'device address does not resolve to a primary player in this group', 'groupId': 1002, 'kind': 'group.command.ack', 'ok': False, 'replies': [], 'schemaVersion': 1, 'seq': 403} |
| AV-15 | AV | 16 张 AV 卡片控制口全量映射 | PASS | 16/16 ok |
| AV-16 | AV | 1 主 + 2 分播同步执行与 3 份回执汇总 | PASS | {'group_ack': {'cardId': 'av.cmd.play', 'error': '', 'groupId': 1002, 'kind': 'group.command.ack', 'ok': True, 'replies': [{'error': '', 'ok': True, 'playerGuid': 'guid-primary-player'}, {'error': '', 'ok': True, 'playerGuid': 'guid-replica-2'}, {'error': '', 'ok': True, 'playerGuid': 'guid-replica-1'}], 'schemaVersion': 1, 'seq': 601}, 'events': [('25', '1', '18', '219587217572'), ('25', '1', '18 |
| AV-17 | AV | unitId=3 与 1002 绑定不符被播放器拒绝 | PASS | {'group_ack': {'cardId': 'av.cmd.play', 'error': 'guid-replica-1: unitId does not match this group device address', 'groupId': 1002, 'kind': 'group.command.ack', 'ok': False, 'replies': [{'error': 'unitId does not match this group device address', 'ok': False, 'playerGuid': 'guid-replica-1'}], 'schemaVersion': 1, 'seq': 10337}, 'rejected': ['guid-primary-player', 'guid-replica-1', 'guid-replica-2' |
| TR-01 | TR | 网关终端分配地址/令牌 | PASS | {'alias': 'Smoke', 'clientRoleId': 3, 'clientRoleName': '终端', 'dispatchToken': 'gateway-gs-token', 'error': '', 'groupId': 1001, 'groupServerHost': '192.168.1.13', 'groupServerPort': 19601, 'guid': 'guid-smoke', 'kind': 'group.auth.resp', 'name': 'Smoke', 'ok': True, 'primary': False, 'requestId': 110} |
| TR-02 | TR | 播放器终端分配地址/令牌 | PASS | {'alias': 'player-primary', 'clientRoleId': 3, 'clientRoleName': '终端', 'dispatchToken': 'player-gs-token', 'error': '', 'groupId': 1002, 'groupServerHost': '192.168.1.13', 'groupServerPort': 19604, 'guid': 'guid-primary-player', 'kind': 'group.auth.resp', 'name': 'player-primary', 'ok': True, 'primary': True, 'requestId': 111} |
| TR-03 | TR | 网关域与播放域分配隔离 | PASS | {'gateway': {'alias': 'Smoke', 'clientRoleId': 3, 'clientRoleName': '终端', 'dispatchToken': 'gateway-gs-token', 'error': '', 'groupId': 1001, 'groupServerHost': '192.168.1.13', 'groupServerPort': 19601, 'guid': 'guid-smoke', 'kind': 'group.auth.resp', 'name': 'Smoke', 'ok': True, 'primary': False, 'requestId': 112}, 'player': {'alias': 'player-replica-2', 'clientRoleId': 3, 'clientRoleName': '终端',  |
| TR-04 | TR | 管理端/主播/分播角色与主键 | PASS | {'mgmt': 2, 'primary': True, 'replica': False} |
| TR-05 | TR | 真实播放器进程上联与鉴权就绪 | PASS | ['[player] STATE guid=guid-primary-player ready=1 group=1002 primary=1 failure=None error=', '[player] STATE guid=guid-replica-1 ready=1 group=1002 primary=0 failure=None error=', '[player] STATE guid=guid-replica-2 ready=1 group=1002 primary=0 failure=None error='] |
| TR-06 | TR | 播放终端错误密码拒绝 | PASS | {'error': 'invalid client account password', 'kind': 'group.auth.resp', 'ok': False, 'requestId': 117} |
| TR-07 | TR | 账号与 GUID 不匹配拒绝 | PASS | {'error': 'client account not found or disabled', 'kind': 'group.auth.resp', 'ok': False, 'requestId': 118} |
| CM-01 | CM | 接入服务器监听 19600 | PASS | port 19600 open |
| CM-02 | CM | 守护进程统一托管全部服务器且健康检查正常 | PASS | {'processCount': 11, 'notRunningOrUnhealthy': []} |
| CM-03 | CM | PostgreSQL sharepanel 8 张表在线 | PASS | 8 |
| CM-04 | CM | group_servers 1001/1002 绑定 | PASS | ['1001\|web-gateway\|smoke-web-proxy', '1002\|player-gs-mgmt\|guid-player-gs-mgmt', '1003\|group-gs-mgmt\|guid-group-gs-mgmt'] |
| CM-05 | CM | MQTT 账号 mqtttst 认证与错密拒绝 | PASS | 0 5 |
| CM-06 | CM | LightShowServer Web 控制台 | PASS | HTTP 200 8339 bytes |
| CM-07 | CM | FileServer HTTP/TCP 服务 | PASS | HTTP 200 71704 bytes + TCP 19605 |
| CM-08 | CM | Linux 核心 CTest 通过（无界面排除 tst_ui） | PASS | spgs_player_sync_e2e_tests 15/15 Test #15: spgs_player_sync_e2e_tests .......   Passed    0.05 sec  100% tests passed, 0 tests failed out of 15  Total Test time (real) =   0.16 sec Test project /home/xong/SHarePanelLightShowServer/build-linux     Start 1: tst_web 1/3 Test #1: tst_web ..........................   Passed    1.89 sec     Start 2: tst_core 2/3 Test #2: tst_core ....................... |
| CM-09 | CM | 六台服务器 Web 状态、中文名称与统一日志格式 | PASS | 6/6 Web+/api/state+/api/logs+displayName+unified-log OK |
| CM-10 | CM | 守护进程 Web 状态、Web 地址与日志接口 | PASS | {'processCount': 11, 'runningCount': 11, 'displayName': '守护进程', 'namedProcesses': 11, 'uiCapable': ['packet-relay-server', 'av-management-ui', 'access-server-ui'], 'web': {'enabled': True, 'host': '0.0.0.0', 'port': 19620}} |
| CM-11 | CM | 日志服务器集中管理统一格式日志 | PASS | {'serverCount': 12, 'logCount': 5242, 'origins': ['守护进程', '接入服务器', '文件服务器', '表演服务器', '音视频管理服务器']} |
