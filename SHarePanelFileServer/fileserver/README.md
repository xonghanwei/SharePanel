# FileServer

无 UI 的常驻文件服务器：同一进程内**同时**接收推送（push）、提供拉取（pull），
并可以主动向对端推送/拉取。传输由线程池承载，工作线程硬上限 20，全程只依赖
Qt Core + Network，不加载整文件。

- 平台：Windows / Linux / macOS / Android，Qt 5.15（core + network），C++17
- 协议：TCP 长连接 + JSON 行控制帧 + 二进制数据帧，帧级 CRC32 + 文件级 SHA-256
- 可靠性：`.part` + `.part.meta` 续传（v3 块级位图，可保留空洞只补缺失块；`--parallel-blocks` 可在单会话内并行补多个块）、文件写锁（进程内 + 跨进程 `QLockFile`）、原子替换、心跳、超时、重试
- 批量：`--send-dir` / `--pull-dir` 递归同步目录树；`--exclude`/`--include` 按 glob 过滤；`--pull-dir` 按 size+mtime（`--sync-hash` 时按 SHA-256）增量，`--send-dir --remote-check` 推送前同样比对远端；`--delete` 可选镜像删除多余文件（`--dry-run` 预览、删除后清理空目录）；`--dir-parallel` 可在单个目录任务内并发传输多个文件，`--order-by`/`--order-desc` 控制这些文件的执行顺序；符号链接默认跳过（`--follow-links` 跟随）
- 安全：可选 `--auth-key` 共享密钥，HMAC-SHA256 挑战-应答握手鉴权（不含加密，TLS 见后续）
- 资源控制：`--limit-rate` 进程级全局带宽上限，`--limit-rate-task` 单连接/单任务上限，`--limit-rate-dir` 目录级共享带宽上限；`--quota` 全局配额、`--quota-dir` 目录配额，超限拒收
- FTP 客户端：`--ftp-host/--ftp-port/--ftp-user/--ftp-password/--ftp-timeout`；单文件/清单/目录递归上传下载（`--ftp-upload`/`--ftp-download`/`--ftp-*-dir`/`--ftp-*-list`），可选上传续传、镜像删除、主动模式与显式/隐式 FTPS；EPSV 优先、PASV 回退，MLSD 优先、LIST 回退，`SIZE`/`MDTM`，下载 `.part` + `REST` 续传，同大小跳过与覆盖保护，复用统计、日志与限速
- Web 远程管理：内置单文件控制台（`--http-port`，默认 9601，`0` 关闭），浏览器完成目录树浏览、文件预览、
  多根目录管理、新建/重命名/删除、文件上传（4 MiB 分片 + 进度/速度 + 断点续传 + 失败重试）与下载，
  以及在线终端列表与节点间推送/拉取/同步（带进度）；与二进制协议监听相互独立，落盘复用路径沙箱、`.part` 原子替换与配额
- 终端发现：UDP 广播 + 种子节点单播心跳（`--discovery-port`/`--node-name`/`--peer`），启动即探测、持续监听，
  正常 2 秒内互相上线，8 秒无心跳判离线，支持跨网段（种子节点单播）
- 可观测：结构化日志，`[FILE_DONE]` / `[DIR_DONE]` / `[SUMMARY]` 可被脚本稳定解析；`--log-json` 输出 NDJSON，`--log-file` 追加落盘，`--log-max-size`/`--log-fields` 支持轮转与字段裁剪

---

## 1. 构建

三端（Windows / Linux / Android）共用同一套源码与协议 v3，构建产物可互操作。
工程只依赖 `core` 与 `network` 两个 Qt 模块，未使用 UI 与第三方库。

### 1.1 Windows

```powershell
cd fileserver
qmake fileserver.pro
mingw32-make -j8
```

产物默认输出到 `..\bin\FileServer.exe`。使用 Qt 5.15.2 + MinGW 8.1 x64 时：

```powershell
C:\Qt\5.15.2\mingw81_64\bin\qmake.exe fileserver.pro
C:\Qt\Tools\mingw810_64\bin\mingw32-make.exe -j8
```

### 1.2 Linux

```bash
cd fileserver
chmod +x build-linux.sh
./build-linux.sh                      # 自动检测 qmake
./build-linux.sh /path/to/Qt          # 指定 Qt 根目录
./build-linux.sh --clean              # 清理后重新构建
QMAKE=/usr/lib/qt5/bin/qmake ./build-linux.sh
```

产物输出到 `../bin/FileServer`（无 `.exe` 后缀）。脚本会自动在 `$PATH`、
`~/Qt/5.15.2/gcc_64`、`/opt/Qt` 等位置查找 qmake。

### 1.3 Android（交叉编译）

前置条件：Qt 5.15.x for Android、Android NDK r21+、Android SDK、JDK 11+。

```bash
cd fileserver
chmod +x build-android.sh
./build-android.sh                                   # 默认 arm64-v8a
./build-android.sh armeabi-v7a                       # 指定 ABI
./build-android.sh --abi arm64-v8a --qt ~/Qt/5.15.2/android
./build-android.sh --clean                           # 清理后重建
```

脚本通过环境变量检测工具链：`ANDROID_NDK_ROOT`、`ANDROID_HOME`、`JAVA_HOME`。
产物为 APK，位于 `../build/android/android-build/build/outputs/apk/`，并复制到
`../bin/`。

Android 端由 `MainActivity` 组装启动参数（见 `android/src/com/fileserver/app/MainActivity.java`）：

```
--listen-port 9600 --http-port 9601 --store-dir /sdcard/FileServer
```

面板同时显示「协议地址」和「网页地址」，复制按钮会一并复制两行。启动后会拉起前台服务
`KeepAliveService`（见 `android/AndroidManifest.xml` 的 `<service>`），并开启 Qt 的
`android.app.background_running`，因此切到手机浏览器访问网页版时进程不会被系统冻结，
HTTP 端口继续响应。

如需自定义端口或存储目录，修改 `MainActivity` 中的 `LISTEN_PORT` / `HTTP_PORT` 常量
与 `resolveStoreDir()`，或通过 `adb shell am start` 传递 intent extra。

---

## 2. 快速开始

### 2.1 纯服务：常驻监听

```powershell
.\FileServer.exe --listen-port 9600 --store-dir D:\share
```

对端可以往 `D:\share` 推送文件，也可以从 `D:\share` 拉取文件。
`store-dir` 不存在时启动即创建。

### 2.2 推送与拉取

```powershell
# 推送：本地 big.bin → 对端 store-dir/assets/big.bin
.\FileServer.exe --listen-port 0 --host 192.168.1.20 --port 9600 `
    --send D:\Videos\big.bin=assets/big.bin

# 拉取：对端 store-dir/assets/big.bin → 本地 .\big.bin
.\FileServer.exe --listen-port 0 --host 192.168.1.20 --port 9600 `
    --pull assets/big.bin=.\big.bin

# 多个任务同时提交（超出出站上限的排队）
.\FileServer.exe --listen-port 0 --host 192.168.1.20 `
    --send D:\a.bin=a.bin --send D:\b.bin=b.bin --pull c.bin=.\c.bin
```

### 2.3 服务 + 出站并行

```powershell
.\FileServer.exe --listen-port 9600 --store-dir D:\share `
    --host 192.168.1.20 --port 9600 `
    --send D:\Videos\a.mp4=assets/a.mp4 `
    --pull logs/today.log=.\today.log
```

只要 `--listen-port` 非 0，出站任务结束后进程继续监听，直到 Ctrl+C。

### 2.4 对接旧版 FileTransferTool

旧服务端只支持 v1：出站时加 `--proto 1`。

```powershell
.\FileServer.exe --listen-port 0 --proto 1 --host 192.168.1.20 `
    --send D:\a.bin=a.bin
```

### 2.5 文件索引与拉取去重

进程启动时会先递归扫描 `--store-dir`，把已有文件路径存入内存索引，并打印一行：

```
[22:00:01.020] [L] 文件索引：D:\share 已收录 128 个文件
```

此后每个 `--pull` 任务先查索引：

- 本地已有该文件且未指定 `--overwrite`：**不建立连接**，直接 `status=skipped`，计入 `SUMMARY` 的 `skipped`，退出码 0；
- 本地没有（或索引条目已被外部删除）：正常拉取，成功后把文件加入索引；
- 指定了 `--overwrite`：始终绕过索引，正常拉取并覆盖。

```
[22:00:05.211] [T:02] 文件索引命中，跳过拉取：D:\share\assets\c.mp4
[22:00:05.211] [FILE_DONE] tid=02 op=pull file=D:\share\assets\c.mp4 status=skipped
```

索引只覆盖 `--store-dir` 下的路径，命中只表示「这个路径存在」，不比较内容；需要以远端为准时请加 `--overwrite`。

### 2.6 目录同步

```powershell
# 推送整棵树：D:\assets 下的相对结构原样落到对端 store-dir\assets
.\FileServer.exe --listen-port 0 --host 192.168.1.20 --port 9600 `
    --send-dir D:\assets=assets

# 拉取整棵树：对端 store-dir\assets → D:\data\assets
.\FileServer.exe --listen-port 0 --host 192.168.1.20 --port 9600 `
    --store-dir D:\data `
    --pull-dir assets=D:\data\assets
```

- 目标目录可省略：`--send-dir D:\assets` 等价于远端 `assets`；`--pull-dir assets` 等价于本地 `.\assets`。
- 目录内文件默认**顺序**传输，每个文件一条独立连接；多个目录任务之间并发。
- `--dir-parallel <n>`（1~16）可在**单个目录任务内**并发 n 个文件，详见下节。
- 只同步普通文件，跳过 `.part` / `.part.meta` 与 `.locks`；空目录也会成功（`files=0`）。
- 单个文件失败不影响同目录其它文件（`--fail-fast` 时则不再启动后续文件）；目录任务退出码取首个失败文件的退出码。
- 旧版对端（`--proto 1`）不支持清单：`--proto 1` 与目录参数互斥，会直接报参数错误（退出码 1）。

**过滤规则（`--exclude` / `--include`，均可重复）**

```powershell
# 不推日志/临时文件，跳过 build 目录
.\FileServer.exe --listen-port 0 --host 192.168.1.20 `
    --exclude "*.log" --exclude "*.tmp" --exclude build `
    --send-dir D:\www=www

# 只拉 txt（白名单）
.\FileServer.exe --listen-port 0 --host 192.168.1.20 `
    --include "*.txt" --pull-dir assets=D:\mirror\assets
```

- 规则作用于**相对同步根目录**的路径：`*` 不跨 `/`、`**` 跨目录、`?` 匹配单个非 `/` 字符。
- 不含 `/` 的规则同时匹配任意层级的文件名；命中目录的规则也作用于其后代（`build` 排除 `build/sub/x.bin`）。
- `--include` 非空时构成白名单，`--exclude` 始终优先。

**增量判定（`--pull-dir`，或 `--send-dir --remote-check`）**

- 拉取：本地不存在 → 拉取；本地存在且 size 相同、mtime 与对端相差 ≤ 2 秒 → `skipped`（不建连接）。
- `--sync-hash`：改用 SHA-256 与清单 `entry.sha` 比较；同大小同 mtime 的内容变化也能发现（推送与拉取都适用）。
- 需要更新的文件允许覆盖本地旧文件；`--overwrite` 关闭增量判定、强制重拉。
- 拉取成功后会把对端 mtime 回写到本地文件，保证下次判定稳定命中。
- 展开阶段的过滤/跳过同样计入 `[DIR_DONE] skipped` 与 `SUMMARY skipped`。

**推送前远端比对（`--send-dir --remote-check`）**

```powershell
# 只推送远端尚无或已变化的文件；已是最新的计入 skipped，不再建连接
.\FileServer.exe --listen-port 0 --host 192.168.1.20 --port 9600 `
    --remote-check --send-dir D:\www=www
```

- 展开本地目录后先对远端发一次 `op=list`（`--sync-hash` 时附 `sha:true`），按相对路径比对。
- 判定最新的条目跳过；远端缺失的推送；远端存在但内容/时间不同的**按文件**允许覆盖，无需全局 `--overwrite`。
- `--overwrite` 表示跳过比对、强制全量推送。
- 推送请求会附带源文件 mtime（`req.mt`），新版本服务端提交后回写；否则第二次比对不会命中。
- 远端目录不存在按空清单处理；对端不支持清单时告警并退化为全量推送；远端多余文件默认保留，配合 `--delete` 可镜像删除（见下节）。
- 对 mtime 判据不放心时加 `--sync-hash` 做严格内容比对。

**镜像删除（`--delete`，谨慎、不可恢复）**

```powershell
# 推送后删除「远端有、本地无」的多余文件，使远端与本地一致
.\FileServer.exe --listen-port 0 --host 192.168.1.20 --port 9600 `
    --remote-check --delete --send-dir D:\www=www

# 拉取后删除「本地有、远端无」的多余文件，使本地与远端一致
.\FileServer.exe --listen-port 0 --host 192.168.1.20 --port 9600 `
    --delete --pull-dir www=D:\www
```

- `--send-dir` 侧必须配合 `--remote-check`：先比对得到远端多余集合，全部推送完成后再逐条发 `op=delete` 删除。
- `--pull-dir` 侧在取到远端清单后扫描本地目录，删除远端不存在的多余文件。
- 只删普通文件：目录与符号链接一律不动；删除完成后会清理**因之变空**的目录（远端经 `op=rmdir`，本地直接 rmdir），仍有内容或被过滤文件保护的目录保留；删除同时清理 `.part`/`.part.meta` 并更新文件索引与配额。
- 被 `--exclude`/`--include` 命中的文件「不受管理」：不参与比对、不会被删除，可用过滤规则保护不想动的文件。
- 删除幂等：目标不存在视为成功（`skipped:true`），重复执行结果一致；删除数通过独立事件 `[DIR_DELETED] op=... deleted=N dir=...` 输出（仅 N>0）。
- `--overwrite` 表示跳过比对、强制全量，因此不执行任何删除；旧服务端不支持 `op=delete` 时删除失败计入 `failed`（已推送文件不受影响），不支持 `op=rmdir` 时空目录清理降级为告警。
- 建议先加 `--dry-run` 预览待删清单，再加 `--delete` 真实执行。

**镜像预览与空目录清理（`--dry-run`）**

```powershell
# 只列出将被删除的文件，不改动任何一端（文件传输照常）
.\FileServer.exe --listen-port 0 --host 192.168.1.20 --port 9600 `
    --remote-check --delete --dry-run --send-dir D:\www=www
```

- `--dry-run` 必须与 `--delete` 同用，否则参数错误（退出码 1）。
- 预览逐条输出 `[DELETE_PLAN] op=<push-dir|pull-dir> type=file path=<...>`；`[DIR_DONE]` 的 `deleted` 保持 0，JSON 增加 `planned` 与 `dry_run=true`。
- 只抑制删除，**文件传输照常执行**；也不预览空目录清理（取决于实际删除结果）。
- 真实执行 `--delete` 时，被删文件的各级父目录在删除完成后由深到浅清理；空目录清理失败只告警，不计入 `failed`。

**符号链接**

- 默认跳过符号链接（客户端扫描与服务端清单一致）。
- `--follow-links` 时按最终目标推送/列出；Windows 创建符号链接需要权限或开发者模式。

**目录内并发（`--dir-parallel`）**

```powershell
# 单个目录任务内最多 8 个文件同时推送
.\FileServer.exe --listen-port 0 --host 192.168.1.20 --port 9600 `
    --dir-parallel 8 --send-dir D:\www=www
```

- 默认 `1`：与 P18 完全一致（目录内顺序传输，不额外创建线程）。
- 取值 2~16 时，目录展开完成后每个文件作为独立子任务并发执行；每个子任务仍有自己的连接、写锁与单连接限速器。
- 统计与日志契约不变：`[FILE_DONE]` 按完成顺序输出，`[DIR_DONE]`/`[SUMMARY]` 的计数与文本格式不变。
- `--fail-fast` 触发后不再启动排队中的文件子任务；未启动的文件不产生 `[FILE_DONE]`，也不计入 `files`/`failed`。
- `--limit-rate` 仍是进程级全局上限；`--limit-rate-task` 是单连接上限，并发后目录任务总速率约为 `n ×` 该值；需要约束子树总量时用 `--limit-rate-dir`（见下）。
- 目录内并发复用出站线程池：并发窗口 = `min(--dir-parallel, --max-outbound - 1)`，目录任务最多占用 `--max-outbound` 个线程；全进程仍受 `--max-threads` 约束（`--max-inbound + --max-outbound ≤ --max-threads`）。

**目录内传输顺序（`--order-by` / `--order-desc`）**

```powershell
# 大文件优先推送，尽快占用带宽
.\FileServer.exe --listen-port 0 --host 192.168.1.20 --port 9600 `
    --order-by size --order-desc --dir-parallel 4 --send-dir D:\www=www

# 最新修改的文件优先拉取
.\FileServer.exe --listen-port 0 --host 192.168.1.20 --port 9600 `
    --order-by mtime --order-desc --pull-dir www=D:\www
```

- `--order-by <name|size|mtime>`，默认 `name`（相对路径升序，行为同 P19）；`--order-desc` 反转顺序。
- 排序发生在展开、过滤、增量判定与 `--remote-check` 比对之后，只改变「先传谁」，不改变「传哪些」与 `--delete` 的删除集合。
- `size`/`mtime`：发送侧取本地实际值（符号链接按目标）；拉取侧取对端清单值（旧服务端缺 mtime 时按 0）。
- 主键相同时按相对路径升序，结果确定可复现；顺序与并发两条路径共用同一排序结果。
- 仅用于 `--send-dir`/`--pull-dir`，单文件任务使用会报参数错误。

**目录级限速（`--limit-rate-dir`）**

```powershell
# assets 子树合计 2 MiB/s（4 个并发连接共享），其余目录不限速
.\FileServer.exe --listen-port 0 --host 192.168.1.20 --port 9600 `
    --dir-parallel 4 --limit-rate-dir assets=2097152 --send-dir D:\www=www

# 多层规则：docs 合计 1 MiB/s，其中 docs/daily 更慢（256 KiB/s）
.\FileServer.exe --listen-port 0 --host 192.168.1.20 --port 9600 `
    --limit-rate-dir docs=1048576 --limit-rate-dir docs/daily=262144 `
    --pull-dir www=D:\mirror\www
```

- `<dir>=<bytes>`，可重复；`dir` 相对**同步根**（`--send-dir` 的本地目录、`--pull-dir` 的远端目录），`.` 表示同步根；不接受绝对路径、`..` 与空路径。
- 匹配按**完整路径段**做最长前缀：`assets` 命中 `assets/js/app.js`，不命中 `assets2/x.bin`；多层规则取路径段最长者，同长度取速率较小者；未命中不限速。
- 每条规则在目录任务内对应一个令牌桶，**该目录下所有并发连接共享**，合计速率 ≤ 规则值；`rate` 为正整数（字节/秒）。
- 有效速率 = min(`--limit-rate`、`--limit-rate-task`、目录规则)；三者可同时使用。
- 仅用于 `--send-dir`/`--pull-dir`，单文件任务使用会报参数错误；不传时行为与 P20 完全一致。

### 2.7 块级位图续传（协议 v3，默认）

v3 把文件切成等长块（1 MiB 起，每文件最多 16384 块），用位图记录每块是否完成，
续传时只补缺失块，`.part` 不截断、允许空洞。双端都是 v3 时自动启用，无需额外参数：

```powershell
# 中断后原样重跑：只补没传完的块，而不是从最后一个连续前缀重来
.\FileServer.exe --listen-port 0 --host 192.168.1.20 --port 9600 `
    --pull big.iso=D:\data\big.iso
```

- 位图随 `.part.meta`（v3）一起持久化，字段为 `block`（块大小）与 `blocks`（十六进制位图）；
- 推送时服务端在 `ready` 回带位图，客户端按缺失块跳块发送；
- 拉取时客户端在 `req` 带位图作为提示，服务端核对实际文件的 `size`/`sha256` 与块大小，
  不一致即忽略提示全量下发；客户端发现双方位图不一致会清空本地 `.part` 后重连重来；
- 只有整块写满才置位，数据帧必须从块首开始且不跨块，否则判 `frame_corrupt`；
- 对 `--proto 1`/`--proto 2` 或旧版对端自动降级为顺序续传（只信任连续前缀），行为与旧版本一致。

### 2.7.1 块级多段并行（`--parallel-blocks`）

默认仍是「补完一块再补下一块」。加上 `--parallel-blocks <n>`（1~64）后，同一会话内
最多同时推进 `n` 个缺失块，双方通过 `req.par` / `ready.par` 协商，对端不回显即自动串行：

```powershell
# 推送与拉取都适用：最多 4 个缺失块并行补
.\FileServer.exe --listen-port 0 --host 192.168.1.20 --port 9600 `
    --parallel-blocks 4 --send D:\data\big.iso=big.iso
```

- 仅 `--proto 3` 可用，`--parallel-blocks > 1` 与 `--proto 1/2` 组合会参数错误（退出码 1）；
- 请求值超过 64 按 64 执行，客户端最终取「服务端回显值」与自身上限的较小者；
- 块内仍必须顺序、跨块可以乱序；已完成块不允许重复写入，跨块帧仍回 `bad_request`；
- 位图与 `.part.meta` 格式不变，中断后继续按块位图续传；全文件 SHA-256 校验与原子提交不变；
- 启用时双方日志输出「块级多段并行：N 段（发送/接收/下发）」，默认值 1 时与旧版逐帧一致。

### 2.8 握手鉴权（`--auth-key`）

服务端配置密钥后，所有入站连接必须先通过 HMAC-SHA256 挑战-应答才能发请求；
客户端配置相同密钥即可通过，推送、拉取、目录同步与清单都会自动带上：

```powershell
# 服务端：强制鉴权
.\FileServer.exe --listen-port 9600 --store-dir D:\share --auth-key "s3cret-shared-key"

# 客户端：提供相同密钥（推送 / 拉取 / 目录同步都适用）
.\FileServer.exe --listen-port 0 --host 192.168.1.20 --port 9600 `
    --auth-key "s3cret-shared-key" --pull big.iso=D:\data\big.iso
```

- 握手：客户端 `hello` → 服务端下发随机 `nonce` → 客户端回
  `HMAC-SHA256(key, "fsauth1:" + nonce)` → 服务端校验后回 `hello_ok`；
- 失败统一回 `error{code:"unauthorized"}` 并关闭连接，客户端退出码 **3**、不重试、不落盘；
- 服务端未启用而客户端配了密钥：客户端收到 `hello_ok{auth:false}`，打一条 WARN 后继续；
- 默认（不配置 `--auth-key`）不产生任何额外帧，与旧版本完全一致；
- 只做身份校验，不加密数据；需要机密性请叠加 VPN（TLS 不在本期范围）。

### 2.9 传输限速与配额

```powershell
# 服务端：全局 8 MiB/s，store-dir 最多占用 50 GiB
.\FileServer.exe --listen-port 9600 --store-dir D:\share `
    --limit-rate 8388608 --quota 53687091200

# 客户端：拉取 / 推送都受 2 MiB/s 限制
.\FileServer.exe --listen-port 0 --host 192.168.1.20 `
    --limit-rate 2097152 --pull big.iso=D:\data\big.iso
```

- `--limit-rate` 单位是字节/秒，`0`（默认）表示不限速；**整个进程共享一个令牌桶**，
  入站接收、入站下发、出站推送、出站拉取都算在内。
- 令牌桶容量为 1 秒额度（下限 64 KiB），因此短时突发会略高于设定值，长传平均速率收敛到设定值。
- `--quota` 单位是字节，`0`（默认）表示不限制；启动时扫描 `store-dir` 统计已占用，
  运行期间每次入站提交即时累加。
- 超配额时服务端回 `error{code:"quota_exceeded"}` 并关闭，**不创建 `.part`、不落盘**，
  客户端退出码 **9** 且不重试。
- 配额只约束接收写入；拉取、清单等只读操作不受影响。

```
[L] 传输限速已启用：全局 8.0 MB/s（入站与出站共享）
[L] 配额已启用：上限 50.0 GB，当前占用 12.3 GB
[S:7ea0fd2d] [WARN] [quota_exceeded] 本次 3.0 GB，已占用 49.0 GB，上限 50.0 GB，拒绝接收
```

### 2.10 细粒度限速与目录配额

```powershell
# 全局 16 MiB/s，单连接最多 2 MiB/s；assets 最多 10 GiB，每 30s 按磁盘实际占用校准
.\FileServer.exe --listen-port 9600 --store-dir D:\share `
    --limit-rate 16777216 --limit-rate-task 2097152 `
    --quota-dir assets=10737418240 --quota-dir logs=104857600 --quota-refresh 30

# 客户端：本任务拉取最多 1 MiB/s（与全局上限同时生效，取更严者）
.\FileServer.exe --listen-port 0 --host 192.168.1.20 `
    --limit-rate-task 1048576 --pull big.iso=D:\data\big.iso
```

- `--limit-rate-task`：每个入站会话、每个出站任务各有一个令牌桶；与 `--limit-rate` 叠加，
  有效速率取两者较小值。`0`（默认）表示不限制单连接。
- `--quota-dir <dir>=<bytes>`：可重复，`dir` 必须位于 `store-dir` 内（`.` 表示根目录），
  不接受绝对路径与 `..`；命中规则 `rel == dir` 或 `dir/` 前缀即计入。
- 全局 `--quota` 与目录规则可同时使用，任一超限都回 `quota_exceeded`（客户端退出码 9、不落盘）。
- `--quota-refresh <sec>`：默认 60 秒，`0` 关闭；周期重扫 `store-dir`，
  用磁盘实际占用覆盖内存计数，可吸收外部进程写入/删除。

```
[L] 单连接限速已启用：每会话/任务 2.0 MB/s
[L] 配额已启用：全局上限 50.0 GB，当前占用 12.3 GB，目录规则 2 条
[L] 配额规则：assets ≤ 10.0 GB；logs ≤ 100.0 MB
[S:7ea0fd2d] [WARN] [quota_exceeded] scope=assets 目录配额不足：assets 本次需要 1.2 GB，已占用 9.8 GB，上限 10.0 GB，拒绝接收
```

### 2.11 结构化 JSON 日志

```powershell
# 服务端：所有日志改为 NDJSON（每行一个 JSON 对象），直接进采集管道
.\FileServer.exe --listen-port 9600 --store-dir D:\share --log-json

# 客户端：JSON 写文件，控制台保持安静（适合任务计划）
.\FileServer.exe --listen-port 0 --host 192.168.1.20 `
    --log-json --log-file D:\logs\sync.ndjson --send-dir D:\assets=assets
```

- `--log-json`：普通日志为 `{"ts","level","scope","msg"}`；关键事件额外带 `event` 与字段：
  - `file_done`：`sid` `op` `file` `size` `status` `sha256` `code`
  - `list_done`：`sid` `op=list` `dir` `files` `status` `code`
  - `dir_done`：`op` `files` `ok` `skipped` `failed` `code` `dir`；`--delete` 时附 `deleted`，P18 起附 `planned`（dry-run 待删数）、`dirs`（清理的空目录数）、`dry_run`
  - `delete_plan`：`--dry-run` 预览到的待删项，字段 `op` `type` `path`
  - `summary`：`tasks` `ok` `failed` `skipped` `bytes` `elapsed` `exit`
- `--log-file <path>`：以追加方式写入该文件；同时**关闭控制台输出与 `\r` 进度行**。
  打开失败（父目录不存在/无权限）→ 启动失败，退出码 1。
- 两者可自由组合；**不加参数时文本格式与之前完全一致**，既有脚本无需改动。
- 不新增协议帧、错误码与退出码。

```
{"level":"info","msg":"接收完成：assets/a.mp4（10.0 MB）","scope":"S:7ea0fd2d","ts":"2026-11-09T19:00:05.228"}
{"event":"file_done","file":"assets/a.mp4","level":"info","op":"push","scope":"S:7ea0fd2d","sha256":"a1b2...","sid":"7ea0fd2d","size":10485760,"status":"ok","ts":"2026-11-09T19:00:05.228"}
{"bytes":20971520,"elapsed":4.82,"event":"summary","exit":0,"failed":0,"level":"info","ok":2,"scope":"L","skipped":0,"tasks":2,"ts":"2026-11-09T19:00:06.780"}
```

### 2.12 日志轮转与字段裁剪

```powershell
# 单文件 10 MB，保留 5 份；NDJSON 只保留 file/status/size
.\FileServer.exe --listen-port 9600 --store-dir D:\share `
    --log-json --log-file D:\logs\server.ndjson `
    --log-max-size 10485760 --log-max-files 5 --log-fields file,status,size
```

- `--log-max-size`：当前文件写满后滚动为 `path.1`、`path.1`→`path.2`…，**按整行滚动**，不会切断一行；`0`（默认）不轮转。
- `--log-max-files`：含当前文件的总份数，默认 5；`1` 表示只保留最新内容。启动时若既有文件已超限会立即滚动。
- `--log-fields`：只保留 JSON **事件**中列出的业务字段；`event/ts/level/scope` 恒保留，普通日志的 `msg` 不受影响。仅用于 `--log-json`。
- 轮转参数必须与 `--log-file` 同用，否则参数错误（退出码 1）；三者默认关闭/空，未使用时行为与之前完全一致。

### 2.13 跨进程文件锁（多实例共享存储）

```powershell
# 两个实例共享 D:\share：同一目标的写入仍互斥，不同目标并行
.\FileServer.exe --listen-port 9600 --http-port 9601 --store-dir D:\share
.\FileServer.exe --listen-port 9602 --http-port 9603 --store-dir D:\share
```

- 锁文件位于 `<store-dir>/.locks/<sha256(路径)>.lock`，按**目标路径**加锁，不是整库单实例锁。
- 冲突时入站返回 `busy_file`（可重试），出站退出码 8；不同目标互不影响。
- 持锁进程被强杀后，新实例依据 PID 判定过期并接管；`--lock-stale <sec>`（0~3600，默认 30）控制「进程仍存在」时的过期阈值，`0` 表示不自动接管。
- `.locks` 不参与启动索引、配额统计与 `op=list` 清单；正常传输结束后目录为空。
- `--no-ipc-lock` 关闭跨进程层，只保留进程内互斥（多实例共享存储时不安全）。

### 2.14 FTP 上传与下载（`--ftp-*`）

除了自有协议，也可以主动连接现成的 FTP 服务器上传/下载文件。支持单文件、清单文件与目录递归；默认明文 FTP，可选显式/隐式 FTPS；数据连接默认被动模式（`EPSV` 优先、`PASV` 回退），也可选主动模式：

```powershell
# 匿名上传：D:\out\a.bin → ftp://ftp.example.com/incoming/a.bin
.\FileServer.exe --listen-port 0 --ftp-host ftp.example.com `
    --ftp-upload D:\out\a.bin=/incoming/a.bin

# 账号密码下载：ftp://192.168.1.30:2121/pub/b.iso → D:\mirror\b.iso
.\FileServer.exe --listen-port 0 --ftp-host 192.168.1.30 --ftp-port 2121 `
    --ftp-user alice --ftp-password s3cret `
    --ftp-download /pub/b.iso=D:\mirror\b.iso

# 目录递归上传（保留相对结构，远端目录自动 MKD）
.\FileServer.exe --listen-port 0 --ftp-host ftp.example.com `
    --ftp-user alice --ftp-password s3cret `
    --ftp-upload-dir D:\site=/www/site

# 目录递归下载 + 镜像删除（远端已不存在的本地文件会被删除）
.\FileServer.exe --listen-port 0 --ftp-host ftp.example.com `
    --ftp-download-dir /pub/tree=D:\mirror\tree --ftp-delete

# 显式 FTPS（AUTH TLS）+ 指定 CA
.\FileServer.exe --listen-port 0 --ftp-host ftp.example.com --ftp-tls `
    --ftp-ca D:\certs\ca.pem --ftp-upload D:\out\a.bin=/incoming/a.bin
```

- 连接顺序：`USER`/`PASS` → `TYPE I`；显式 FTPS 在 `220` 之后先 `AUTH TLS` 握手，再 `PBSZ 0`/`PROT P`；隐式 FTPS 连接即握手（端口默认 990）。
- 数据连接：默认 `EPSV`（失败回退 `PASV`），地址取控制连接对端地址，兼容 NAT；`--ftp-active` 改为客户端监听并由服务端连回（`PORT`/`EPRT`，与 TLS 互斥）。
- 上传：远端同大小视为已是最新（`status=skipped`）；大小不同且未加 `--overwrite` 返回 `exists`（退出码 4）；加 `--overwrite` 整文件重传；`--ftp-upload-resume` 时若 `0 < 远端大小 < 本地大小`，按 `REST` 从远端大小续传。
- 下载：本地最终文件已存在且未加 `--overwrite` 直接 `exists`；本地 `.part` 非空时用 `REST` 续传，完成后按远端大小校验并原子提交，同时回写 `MDTM`。
- 目录递归：`--ftp-upload-dir <local>[=<remote>]`、`--ftp-download-dir <remote>[=<local>]`；上传时远端目录逐个 `MKD`（已存在视为成功），空目录也会创建；递归深度上限 64，符号链接默认不跟随。
- 清单批量：`--ftp-upload-list <file>`/`--ftp-download-list <file>`，每行一个 `本地=远端` 或 `远端=本地`，忽略空行与 `#` 注释。
- 镜像删除：`--ftp-delete` 仅用于目录任务，删除对端多余文件并由深到浅清理空目录；`--dry-run` 只输出 `[DELETE_PLAN]`，不改动任何文件。
- 并发与限速：目录任务支持 `--dir-parallel`/`--order-by`/`--fail-fast`，`--limit-rate`/`--limit-rate-task`/`--limit-rate-dir` 均生效。
- 日志：`[FILE_DONE] op=ftp-push|ftp-pull`、`[DIR_DONE] op=ftp-push-dir|ftp-pull-dir`，接入同一套 `[SUMMARY]` 与退出码。
- 错误码：`network`（2）、`timeout`（6）、`unauthorized`/`not_found`/`ftp_error`/`tls_error`/`tls_unavailable`（3）、`exists`/`local_error`/`no_space`（4）。
- FTPS 依赖 Qt 5.15 的 OpenSSL 1.1 运行时（`libssl-1_1-x64.dll`/`libcrypto-1_1-x64.dll`）；缺失时任务立即失败为 `tls_unavailable`，不会空等握手超时。

### 2.15 网页版（浏览器远程管理控制台）

服务端内置一个轻量 HTTP 服务，与二进制协议监听并行工作。局域网内用浏览器打开地址即可
完成全部管理操作，无需安装任何客户端：

- **布局分区**：顶部「节点身份栏」（SN / 名称 / 端口），左侧「终端节点」，中间「本地文件」，
  底部「运行日志」，右侧可滑出「传输任务」抽屉；窄屏（≤1000px）自动改为上下堆叠；
  界面尽量不常驻说明文字，操作提示以悬停（hover）气泡或 `title` 呈现；
- **节点身份**：SN 为节点唯一标识（`FS-YYYYMMDD-XXXXXX`，创建时自动生成后不可修改，展示在节点名下方
  并作为界面索引）；名称可在顶部直接编辑，**实时保存**（600ms 防抖），自动过滤 `\ / : * ? " < > |`
  与控制字符，并与其它在线终端做重名校验；
- **文件系统观察**：左侧为终端节点树，右侧为本地文件列表（表格）与内容预览（文本 / 图片）；
- **多目录管理**：可添加多个根目录、切换当前根目录，配置持久化在 `<store-dir>/.fileserver/node.json`
  （SN、名称、根目录、种子节点都会保存，重启后原样恢复）；
- **文件操作**：新建目录、重命名、删除（文件 / 目录递归）、多文件上传、下载；
- **在线终端树**：左侧以树状列表展示其它终端节点，展开节点即列出它当前根目录下的文件/子目录，
  可「上级」「刷新」逐层浏览；文件支持逐项勾选、表头「全选本页」、节点级全选（跨页），
  行内 `Ctrl/Cmd` 多选与 `Shift` 区间选择，勾选状态按「节点+路径」保存（分页/滚动/自动刷新/刷新页面都不丢），
  勾选后「拉取到当前目录」才可点，拉取期间每行显示 `排队中 / 拉取 x% / 完成 / 失败`，顶部汇总进行中·完成·失败数；
- **节点间传输**：把本地文件/目录推送到对端、从对端拉取到本地指定目录、镜像同步目录，带进度、可取消；
- **浮动消息**：每个传输任务以右下角浮层展示「动作 · 目标」「百分比」「成功/失败」，完成 4 秒后自动收起，
  失败保留待确认；浮层「详情」直接打开任务抽屉，顶部「任务」按钮常驻入口并显示进行中数量；
- **运行日志**：底部独立日志面板（不遮挡主操作区），1.5 秒增量拉取，支持级别筛选（全部 / INFO+ /
  WARN+ / 仅 ERROR）、关键词搜索并高亮、自动滚动（手动上滚自动暂停）、清空视图与折叠；
  收起时未读的告警/错误数以角标显示；
- **自动发现**：节点启动即广播探测并持续监听，正常 2 秒内（≤3 秒）自动出现在彼此列表里。

```powershell
# 协议 9600 + 网页 9601，浏览器访问 http://<本机IP>:9601/
.\FileServer.exe --listen-port 9600 --store-dir D:\share --http-port 9601

# 只要网页版，不要二进制协议监听
.\FileServer.exe --listen-port 0 --http-port 9601 --store-dir D:\share

# 关闭网页版（与旧版本行为一致）
.\FileServer.exe --listen-port 9600 --store-dir D:\share --http-port 0

# 跨网段：指定节点名与种子节点（可重复），种子节点之间用 UDP 单播互相发现
.\FileServer.exe --listen-port 9600 --store-dir D:\share ^
    --node-name office-pc --discovery-port 9610 --peer 10.0.0.12:9610 --peer 10.0.1.30:9610

# 关闭终端发现（UDP 9610 不可用时）
.\FileServer.exe --listen-port 9600 --store-dir D:\share --discovery-port 0
```

#### 2.15.1 终端自动发现

| 项目 | 说明 |
|---|---|
| 传输 | UDP，默认端口 9610（`--discovery-port`，0 表示关闭） |
| 心跳 | 每 2 秒一次，逐网卡向各自子网定向广播（如 `192.168.1.255`）+ 向种子节点单播（跨网段靠这一条） |
| 报文 | `{"magic":"FileServerNode","v":1,"sn","id","name","proto","http","ts"}`（`sn` 为节点唯一标识） |
| 上线 | 收到心跳即登记，最长 2 秒内可见（满足 <3 秒） |
| 离线 | 8 秒无心跳标记离线；5 分钟无心跳移出列表 |
| 种子 | `--peer host[:port]` 或网页「在线终端 → 添加种子节点」，写入 `node.json` 重启保留 |
| 自身 | 节点 ID / SN / 名称 / 根目录 / 种子全部持久化在 `node.json`，同一 store-dir 重启保持不变；SN 格式 `FS-YYYYMMDD-XXXXXX`，历史配置缺少 SN 时启动自动补全 |

跨网段时广播不生效，把对端的 `IP:9610` 配成种子节点即可：种子收到心跳后会互相单播，
两端都能看到对方；数据面（9600/9601）走普通 TCP，不受网段限制（需放行对应端口）。

##### 2.15.1.1 多网卡与跨网段

**多网卡**：同一台机器同时插网线又连 Wi-Fi（例如 `192.168.1.100` + `192.168.150.33`）时，
心跳会逐网卡发送——程序枚举所有在线网卡，分别向各自的子网定向广播（`192.168.1.255`、
`192.168.150.255`）。不要依赖单独一条 `255.255.255.255`：Linux 上它只会从默认路由网卡发出，
另一侧网段的节点永远收不到。

**跨网段能走多远，取决于边界设备是否做 NAT**：

| 拓扑 | 发现 | 数据面 | 做法 |
|---|---|---|---|
| 同一二层网段（同交换机，或 AP 工作在桥接/AP 模式） | 广播可达，2 秒内互相出现 | 直连 | 无需任何配置 |
| 两台路由器/AP 各自 NAT（如 `192.168.1.0/24` 与 `192.168.150.0/24`） | 外侧看不到内侧；内侧靠默认路由能访问外侧 | 内→外可用，外→内不通 | 内侧把外侧 `IP:9610` 配成种子单向拉起；要双向全自动必须把 AP 改成桥接模式 |

不建议用「在中间主机上开 `ip_forward` + NAT」凑跨网段：NAT 之后对端看到的是中转主机地址，
两个节点会共用同一个 IP，只能靠端口区分；若再叠加 DNAT 做反向，端口又会与中转主机自身的
9600/9601 冲突。把 AP 改成桥接（或让所有设备连同一个 AP）是唯一没有这些副作用的做法。

**排查顺序**（逐条执行，定位到具体一层）：

```powershell
# 1. 是否二层可达
ping 192.168.150.2
# 2. 数据面端口是否可达（网页端口）
curl.exe -s -o NUL -w "%{http_code}`n" http://192.168.150.2:9601/api/state
# 3. 本机看到的对端地址是否符合预期（有 NAT 时会显示 NAT 后的源地址）
curl.exe -s http://127.0.0.1:9601/api/state
```

1 通、2 不通：对端防火墙未放行（见 3.8）；1、2 都通但列表里没有：广播被挡，改用
`--peer <对端IP>:9610` 加种子；列表里对端 IP 与预期不符：中间有 NAT，按上表处理。

#### 2.15.2 HTTP API

| 方法与路径 | 说明 |
|---|---|
| `GET /` | 内嵌控制台页面（单文件，无外部依赖） |
| `GET /api/state` | 节点信息（含 `sn`）、根目录、当前根、在线终端、种子、端口配置 |
| `GET /api/nodes?sn=` | 以 SN 为核心索引的节点列表；带 `sn` 时精确查一个节点 |
| `POST /api/node/name` | `{name}` 修改节点名称：清洗非法字符、重名校验（409），成功即落盘并更新心跳 |
| `GET /api/logs?since=&limit=` | 运行日志增量拉取：`{ok,last,entries:[{seq,ts,level,scope,msg}]}` |
| `GET /api/autostart` | 自启动状态：`{ok,supported,installed,running,serviceName,detail}` |
| `POST /api/autostart` | `{enabled:true}` 注册并启动、`{enabled:false}` 停止并卸载；返回最新状态与 `message` |
| `GET /api/tree?root=&path=` | 目录一层清单（懒加载树）：`{ok,root,path,entries:[{name,dir,size,mtime}]}` |
| `GET /api/peer/tree?peerId=&path=` | 代浏览对端目录（浏览器跨域限制，由本机转发）：返回与 `/api/tree` 相同结构 |
| `GET /api/preview?root=&path=` | 文件预览：文本返回 `{kind:"text",text,truncated}`，图片/二进制返回 `kind` |
| `GET /download?root=&path=` | 下载文件（`Content-Disposition` 支持中文名） |
| `GET /raw?root=&path=` | 内联返回文件内容（图片预览用） |
| `GET /api/upload/status?root=&dir=&name=` | 续传查询：`{ok,offset(已有 .part 字节数),complete,size}` |
| `POST /upload?root=&dir=&name=` | 请求体即文件内容（`Content-Length` 必须），响应 `{ok,name,size}` |
| `POST /upload?root=&dir=&name=&offset=&total=` | 分片续传：`offset` 为分片起点、`total` 为文件总大小；返回 `{ok,offset,complete}`，非末片 `complete=false`；`offset` 与已落盘 `.part` 长度不一致时回 409 并附实际 `offset` |
| `POST /api/fs/mkdir` | `{root,path}` 新建目录 |
| `POST /api/fs/rename` | `{root,from,to}` 重命名文件或目录 |
| `POST /api/fs/delete` | `{root,path,recursive}` 删除文件 / 目录（拒绝删除根目录） |
| `POST /api/roots/add` | `{path,label}` 添加根目录，返回最新 `roots` |
| `POST /api/roots/remove` | `{index}` 移除根目录（至少保留一个，不删文件） |
| `POST /api/roots/active` | `{index}` 切换当前根目录 |
| `POST /api/peers/add` | `{host,port}` 添加种子节点 |
| `POST /api/peers/remove` | `{host}` 移除种子节点（传完整 `host:port`） |
| `POST /api/transfer` | `{action,peerId,root,path,remotePath,deleteExtras,overwrite}` 发起节点间传输 |
| `POST /api/transfer/cancel` | `{id}` 取消排队或进行中的任务 |
| `GET /api/transfers` | 全部传输任务快照：`{state,done,total,currentFile,filesOk,filesFailed,message,...}` |

`action` 取值：`push`（推文件）、`pushDir`（推目录）、`pull`（拉文件）、`pullDir`（拉目录）、
`sync`（目录镜像同步，`deleteExtras=true` 时删除对端多余文件）。`path` 是本地根目录内相对路径，
`remotePath` 是对端根目录内相对路径；`peerId` 取自 `/api/state` 的 `peers`。

- 上传为 4 MiB 分片 + 断点续传：每个分片单独请求，页面显示百分比、已传/总量与实时速度；
  分片失败自动重试 3 次（0.6s/1.2s 退避），仍失败则保留 `.part` 并在「未完成」区域列出，
  重新选择同名文件即可从断点继续；刷新页面后未完成记录仍在（localStorage），目标已存在且大小一致则直接跳过。
  末片校验通过后 `fsync` + 原子替换为正式文件，`.part` 自动清理。
- 传输复用协议层出站引擎：单任务 3 次重试、`.part` 续传、块级校验，进度通过 `progressCallback`
  回写任务表，网页每 2.5 秒轮询一次；最多 3 个任务并行，其余排队。
- 路径规则与协议一致：默认只接受根目录内的相对路径，绝对路径、`..`、越界符号链接一律 400；
  `--allow-any-path` 时对 `store-dir` 放开沙箱。
- 上传落盘走 `.part` + `fsync` + 原子替换，并复用 `--quota`/`--quota-dir` 与磁盘空间检查。
- 网页连接由独立线程池承载（≥32 线程），浏览器预连接空闲 3 秒自动断开，
  不会挤占协议服务的入站线程池；端口被占用时只打 WARN，不影响协议监听。
- 安卓端点「网页地址」即可在手机浏览器打开本机服务；切换应用后仍可访问（前台服务保活）。

```text
[22:00:00.100] [L] 网页版已启动：http://*:9601/（局域网免鉴权，可浏览/上传/下载）
[22:00:00.101] [L] 终端发现已启动：udp/9610，节点 office-pc (3f7c1d20)
[22:00:02.140] [L] 发现终端：living-room (9a2b41cd) 10.0.0.12
```

> 网页版与协议一样是明文、无鉴权的，只建议在可信局域网使用。

### 2.16 作为动态库嵌入其他工程

`fileserverlib/` 把服务端核心（协议 v3 + 网页版）编译成独立动态库
（Windows `FileServerLib.dll`、Linux `libFileServerLib.so`、Android
`libFileServerLib_<abi>.so`），宿主持有 `FileServer` 对象即可在自己的进程里提供文件服务。

**Windows**

```powershell
# 构建 DLL（产物：bin/FileServerLib.dll + bin/libFileServerLib.a）
mkdir build-library; cd build-library
qmake ../fileserverlib/fileserverlib.pro -spec win32-g++
mingw32-make -j8

# 可选：编译并运行示例宿主
mkdir ../build-demo; cd ../build-demo
qmake ../fileserverlib/example/example.pro -spec win32-g++
mingw32-make -j8
..\bin\FileServerLibDemo.exe D:\share 30 9600 9601
```

**Linux**

```bash
cd fileserverlib
chmod +x build-linux.sh
./build-linux.sh                 # 共享库 + 示例宿主
./build-linux.sh --no-demo       # 只构建共享库
./build-linux.sh --clean         # 清理后重新构建
./build-linux.sh /opt/Qt/5.15.2/gcc_64   # 指定 Qt 根目录
```

产物为 `bin/libFileServerLib.so.1.0.0`（SONAME `libFileServerLib.so.1`）及
`libFileServerLib.so` / `.so.1` 符号链接，示例宿主输出到 `bin/FileServerLibDemo`。
宿主工程用 `-L<repo>/bin -lFileServerLib` 链接，头文件加
`<repo>/fileserverlib/include`；运行时可用 `-Wl,-rpath,$ORIGIN`、`QMAKE_RPATHDIR`
（示例工程已加）或 `LD_LIBRARY_PATH=<repo>/bin` 找到共享库。
脚本依赖 Qt 5.15 的 `core` + `network` 开发包（如 `qtbase5-dev`）与 g++，
qmake 从 `$PATH` 或 `QMAKE=` 指定的路径查找。

**Android（纯 C++ .so，无 JNI）**

```bash
cd fileserverlib
chmod +x build-android.sh
./build-android.sh                        # 默认四种 ABI：arm64-v8a/armeabi-v7a/x86/x86_64
./build-android.sh --abi arm64-v8a        # 只构建一个 ABI
./build-android.sh --abis "arm64-v8a x86_64"
./build-android.sh --qt /c/Qt/5.15.2/android   # Windows Git Bash 下的 Qt 路径
./build-android.sh --clean
```

需要 Qt 5.15 for Android 套件与 Android NDK r21+；脚本按平台自动探测 Qt、NDK，
也可通过 `ANDROID_NDK_ROOT` / `ANDROID_NDK` 指定 NDK。产物为
`bin/android/<abi>/libFileServerLib_<abi>.so`（最低 API 21），文件名带 ABI 后缀是
Qt for Android 的约定。

在 Qt for Android 宿主工程的 `.pro` 中接入：

```qmake
QT += network
INCLUDEPATH += $$PWD/<repo>/fileserverlib/include
android {
    for(abi, ANDROID_ABIS) {
        LIBS += -L$$PWD/<repo>/bin/android/$$abi -lFileServerLib_$$abi
        ANDROID_EXTRA_LIBS += $$PWD/<repo>/bin/android/$$abi/libFileServerLib_$$abi.so
    }
}
```

- 只导出 C++ 接口（`fileserver.h`），没有 JNI/Java 封装；宿主需是 Qt for Android
  或 NDK 工程，并在带 `QCoreApplication` 事件循环的线程里 `start()`。
- `ANDROID_EXTRA_LIBS` 会把对应 ABI 的 `.so` 打进 APK；Qt5 Core/Network 与
  `libc++_shared.so` 由宿主工程负责打包（Qt 工程会自动处理）。
- 库内部已按 ABI 隔离中间产物，四种 ABI 可依次在同一份源码上构建。

```cpp
#include "fileserver.h"

FileServer server;
FileServer::Options options;
options.storeDir = "D:/share";
options.listenPort = 9600;   // 0 = 只开网页版
options.httpPort = 9601;     // 0 = 只开协议
options.globalQuotaBytes = 10LL * 1024 * 1024 * 1024;

QString error;
if (!server.start(options, &error))
    qWarning() << error;

// 接入宿主日志：level 0/1/2/3 = info/warn/error/debug
FileServer::installLogHandler([](int level, const QString &scope, const QString &text) {
    myLogger(level, scope, text);
});
```

- 对外只有 [fileserver.h](../fileserverlib/include/fileserver.h) 一个头文件，
  内部实现（`ServerCore`/`HttpServer`/配额/锁）不暴露。
- 宿主**必须运行 Qt 事件循环**（`QCoreApplication::exec()`）：协议监听在主线程 accept；
  网页版有独立线程，不受事件循环暂停影响。
- `start()`/`stop()` 需同线程调用；析构会自动 `stop()`；端口冲突、目录不可用时
  `start()` 返回 false 并给出 `error`，此时不会半启动。
- 统计用 `stats()`（ok/failed/skipped/bytes/activeInbound），`resetStats()` 清零。
- 库内日志是进程级全局的，多个实例共享同一个 `installLogHandler`。
- 与 CLI 一致：协议端口启动失败即失败；只有网页版失败（且协议也在跑）时降级为告警。
- 除服务端能力外还导出出站调用：`pullDirectory()` / `pullFile()` / `sendFile()`
  （对应 CLI 的 `--pull-dir` / `--pull` / `--send`），均为同步执行，需在带事件循环的线程调用。


---

## 3. 常见场景配方

### 3.1 批量推送整个目录

一条命令递归推送整棵树，保留相对结构：

```powershell
.\FileServer.exe --listen-port 0 --host 192.168.1.20 --port 9600 `
    --retries 3 --send-dir D:\Videos=assets
```

- 远端子目录会自动创建（`D:\Videos\2026\a.mp4` → `<对端 store-dir>\assets\2026\a.mp4`）。
- 单个文件失败不影响同目录其它文件；结束后看 `[DIR_DONE]` 与 `[SUMMARY]`，
  失败文件的退出码作为目录任务的退出码。
- 需要**过滤**（例如只传 `*.mp4`）时，仍可用 PowerShell 枚举生成多个 `--send`
  （每个文件一个任务、一条连接）：

```powershell
$src  = 'D:\Videos'
$argv = @('--listen-port','0','--host','192.168.1.20','--retries','3','--max-outbound','8')
Get-ChildItem $src -File -Recurse -Filter *.mp4 | ForEach-Object {
    $rel = $_.FullName.Substring($src.Length).TrimStart('\').Replace('\','/')
    $argv += @('--send', ($_.FullName + '=' + $rel))
}
& .\FileServer.exe @argv
```

- 文件很多时注意 Windows 命令行长度上限（约 8 K 字符），可按每批 50 个循环执行。

### 3.2 只拉取本地缺失的文件

文件索引会自动跳过本地已有的文件，缺什么拉什么：

```powershell
# 整目录增量：本地已存在的文件计 skipped，不建立连接
.\FileServer.exe --listen-port 0 --host 192.168.1.20 --port 9600 `
    --store-dir D:\data --pull-dir assets=D:\data\assets

# 指定清单
.\FileServer.exe --listen-port 0 --host 192.168.1.20 --port 9600 `
    --store-dir D:\data `
    --pull a.bin=D:\data\a.bin --pull b.bin=D:\data\b.bin --pull c.bin=D:\data\c.bin
```

`--store-dir` 要与实际保存目录一致才会命中索引；跳过的文件在 `[SUMMARY]` 里计入 `skipped`。
需要强制以远端为准时加 `--overwrite`。

### 3.3 中断后续传（拉取或推送）

同一命令原样重跑即可，不需要额外参数：

```powershell
# 第一次被 Ctrl+C / 断网 / 强杀中断后，再次执行同一条命令
.\FileServer.exe --listen-port 0 --host 192.168.1.20 `
    --pull big.iso=D:\data\big.iso
```

- 接收端会保留 `big.iso.part` 与 `big.iso.part.meta`，重跑时按 `.meta` 续传（v3 补缺失块，v1/v2 从 `verified` 偏移继续）；
- **不要**加 `--no-resume`，**不要**手工删除 `.part`；
- 源文件已变化（大小或 SHA-256 不同）时元数据校验不通过，会丢弃 `.part` 从 0 重传；
- 完成后用 `Get-FileHash D:\data\big.iso -Algorithm SHA256` 与源比对。

### 3.4 常驻接收 + 定时批量拉取

`--listen-port` 非 0 时，出站任务全部完成后进程继续监听，直到 Ctrl+C：

```powershell
.\FileServer.exe --listen-port 9600 --store-dir D:\share --drain 30 `
    --host 192.168.1.20 --port 9600 `
    --pull reports/a.csv=D:\incoming\a.csv `
    --pull reports/b.csv=D:\incoming\b.csv
```

### 3.5 对接旧版 FileTransferTool 服务端

旧服务端只支持 v1，且没有 CRC32 与心跳，大文件校验期间容易误判超时：

```powershell
.\FileServer.exe --listen-port 0 --proto 1 --timeout 120 --retries 3 `
    --host 192.168.1.20 --send D:\big.bin=big.bin
```

### 3.6 定时任务（任务计划程序）

日志必须输出到文件（无人读取的管道会写阻塞），用一个包装脚本：

```powershell
# D:\scripts\pull-daily.ps1
& D:\bin\FileServer.exe --listen-port 0 --host 10.0.0.5 --port 9600 `
    --retries 5 --pull reports/daily.csv=D:\data\daily.csv *>> D:\logs\pull.log
exit $LASTEXITCODE
```

```powershell
schtasks /Create /TN "FileServer Pull" /SC DAILY /ST 02:00 /RL HIGHEST `
    /TR "powershell -NoProfile -ExecutionPolicy Bypass -File D:\scripts\pull-daily.ps1"
```

脚本返回非 0 退出码时，任务计划会把该次运行标记为失败，可直接在任务历史里看到。

### 3.7 并发容量调优

```powershell
# 入站压力大：提高入站并发；出站批量拉取多：提高出站并发
.\FileServer.exe --listen-port 9600 --store-dir D:\share `
    --max-inbound 12 --max-outbound 8 --max-threads 20
```

- 三者必须满足 `max-inbound + max-outbound ≤ max-threads ≤ 20`；
- 入站超过上限会立即返回 `busy`（不排队），客户端按 `--retries` 退避重试；
- 快速验证配置：`python fileserver\tests\p5soak.py --minutes 1 --workers 20`。

### 3.8 端口占用、防火墙与结果核对

```powershell
# 端口是否被占用（占用时启动退出码 1）
netstat -ano | Select-String ':9600'

# 放行入站端口（管理员）
netsh advfirewall firewall add rule name="FileServer 9600" dir=in action=allow protocol=TCP localport=9600
# 网页版端口（默认 9601）同样需要放行，否则浏览器打不开
netsh advfirewall firewall add rule name="FileServer 9601" dir=in action=allow protocol=TCP localport=9601

# 结果核对：先看退出码，再看 SUMMARY 与逐文件状态
.\FileServer.exe --listen-port 0 --host 127.0.0.1 --send .\a.bin=a.bin
"exit=$LASTEXITCODE"
Select-String -Path D:\logs\server.log -Pattern '\[SUMMARY\]|status=failed'
```

失败后直接重跑同一命令即可：已完成的文件会被判为幂等跳过，只有未完成的会继续。

---

## 4. 参数

| 参数 | 取值 | 默认 | 说明 |
|---|---|---|---|
| `-h`, `--help` | — | — | 打印帮助后退出（退出码 0） |
| `-v`, `--version` | — | — | 打印版本 |
| `--listen-port <port>` | 0~65535 | 9600 | 监听端口；`0` 表示不监听 |
| `--listen-address <addr>` | IP | 0.0.0.0 | 绑定地址 |
| `--http-port <port>` | 0~65535 | 9601 | 网页版 HTTP 端口；`0` 表示关闭 |
| `--discovery-port <port>` | 0~65535 | 9610 | 终端发现的 UDP 端口；`0` 表示关闭发现 |
| `--node-name <name>` | 非空 | 主机名 | 终端发现里显示的节点名 |
| `--peer <host[:port]>` | 可重复 | 空 | 种子节点（跨网段发现），`port` 缺省为 `--discovery-port` |
| `--store-dir <dir>` | 目录 | 当前目录 | 对外/接收文件的根目录 |
| `--allow-any-path` | 开关 | 关 | 放开路径沙箱（仅受控环境） |
| `--follow-links` | 开关 | 关 | 目录扫描与 `op=list` 清单跟随符号链接；默认跳过 |
| `--timeout <sec>` | 1~3600 | 30 | 连接与空闲超时 |
| `--chunk <bytes>` | 1024~4194304 | 65536 | 数据帧负载大小 |
| `--auth-key <key>` | ≥8 字符 | 空 | 握手鉴权共享密钥；服务端非空即强制校验，客户端非空即自动应答 |
| `--limit-rate <bytes>` | ≥0 | 0 | 进程级全局带宽上限（字节/秒）；`0` 表示不限速 |
| `--quota <bytes>` | ≥0 | 0 | `store-dir` 容量上限（字节）；超限时入站推送回 `quota_exceeded` |
| `--limit-rate-task <bytes>` | ≥0 | 0 | 单连接/单任务带宽上限（字节/秒）；与 `--limit-rate` 取更严者 |
| `--limit-rate-dir <dir>=<bytes>` | 相对同步根且 bytes>0 | 空 | 目录级限速，可重复；目录下并发连接共享该上限，`dir` 相对同步根（`.` 表示根）；需配合 `--send-dir`/`--pull-dir` |
| `--quota-dir <dir>=<bytes>` | 相对路径且 bytes>0 | 空 | 目录配额，可重复；`dir` 必须在 `store-dir` 内，`.` 表示根 |
| `--quota-refresh <sec>` | 0~3600 | 60 | 配额周期校准间隔；`0` 表示关闭 |
| `--log-json` | 开关 | 关 | 日志改为每行一个 JSON 对象（NDJSON） |
| `--log-file <path>` | 文件路径 | 空 | 日志追加写入该文件，同时关闭控制台输出与进度行；打开失败退出码 1 |
| `--log-max-size <bytes>` | ≥0 | 0 | 单文件上限，0 不轮转；需与 `--log-file` 同用 |
| `--log-max-files <n>` | 1~1000 | 5 | 轮转保留份数（含当前文件）；需与 `--log-file` 同用 |
| `--log-fields <list>` | 逗号分隔 | 空 | JSON 事件字段白名单；仅用于 `--log-json` |
| `--lock-stale <sec>` | 0~3600 | 30 | 跨进程锁过期判定秒数；`0` 表示不自动接管 |
| `--no-ipc-lock` | 开关 | 关 | 禁用跨进程文件锁，仅保留进程内互斥 |
| `--install-autostart` | 开关 | 关 | 注册开机自启动（Windows 服务 / Linux systemd 单元）并按当前参数立即启动 |
| `--uninstall-autostart` | 开关 | 关 | 停止并删除自启动服务 / 单元 |
| `--autostart-status` | 开关 | 关 | 打印安装状态与服务状态，并探测协议/网页端口是否在响应 |
| `--service-name <name>` | 非空 | FileServer | 服务名 / systemd 单元名；可并存多个实例 |
| `--service-run` | 开关 | 关 | 内部使用：由服务管理器拉起时进入服务宿主模式 |
| `--max-threads <n>` | 1~20 | 20 | 工作线程总上限 |
| `--max-inbound <n>` | 1~20 | 16 | 入站会话并发上限 |
| `--max-outbound <n>` | 1~20 | 4 | 出站任务并发上限 |
| `--drain <sec>` | 0~300 | 10 | Ctrl+C 后等待在途会话收尾 |
| `--verbose` | 开关 | 关 | 输出协议级调试日志 |
| `--host <host>` | IP/主机名 | — | 出站目标；有任务时必填 |
| `--port <port>` | 1~65535 | 9600 | 出站目标端口 |
| `--send <local[=remote]>` | 可重复 | — | 推送；`remote` 缺省为源文件名 |
| `--pull <remote[=local]>` | 可重复 | — | 拉取；`local` 缺省为当前目录下的远端文件名 |
| `--send-dir <localDir[=remoteDir]>` | 可重复 | — | 递归推送目录树；`remoteDir` 缺省为本地目录名；要求 `--proto 2` |
| `--pull-dir <remoteDir[=localDir]>` | 可重复 | — | 递归拉取目录树（先取对端清单）；`localDir` 缺省为远端目录名；要求 `--proto 2` |
| `--exclude <glob>` | 可重复 | — | 目录同步排除规则（相对路径；`*` 不跨目录，`**` 跨目录） |
| `--include <glob>` | 可重复 | — | 目录同步包含规则；非空时为白名单，`--exclude` 优先 |
| `--sync-hash` | 开关 | 关 | 增量判定改用 SHA-256：用于 `--pull-dir`，或配合 `--send-dir --remote-check`；需服务端支持 `entry.sha` |
| `--remote-check` | 开关 | 关 | `--send-dir` 推送前先取远端清单，按 size+mtime（`--sync-hash` 时按 SHA-256）跳过已是最新的文件；`--overwrite` 时强制全量 |
| `--delete` | 开关 | 关 | 镜像删除多余文件（不可恢复）：`--pull-dir` 删除本地多余文件；`--send-dir --remote-check` 删除远端多余文件；过滤规则命中的文件不删除 |
| `--dry-run` | 开关 | 关 | 预览镜像删除：配合 `--delete` 时只输出 `[DELETE_PLAN]` 待删清单，不实际删除（文件传输照常） |
| `--op <send\|pull>` | 枚举 | — | 单任务兼容模式 |
| `--source <path>` | 路径 | — | `--op send` 的本地源 |
| `--remote <path>` | 相对路径 | — | `--op pull` 的远端路径 |
| `--dest <path>` | 路径 | — | `--op` 模式的目标路径 |
| `--proto <1\|2\|3>` | 枚举 | 3 | 出站协议版本（3=块级位图续传，2=目录同步所需，1=旧版兼容） |
| `--parallel-blocks <n>` | 1~64 | 1 | 单会话并行的块段数（1=串行）；需 `--proto 3`，以对端 `ready.par` 回显为准 |
| `--retries <n>` | 0~10 | 3 | 出站可重试错误的次数 |
| `--no-resume` | 开关 | 关 | 忽略 `.part`，从 0 开始 |
| `--overwrite` | 开关 | 关 | 允许覆盖已存在的最终文件 |
| `--fail-fast` | 开关 | 关 | 任一任务失败后不再启动排队任务（目录任务内同样生效） |
| `--dir-parallel <n>` | 1~16 | 1 | 单个目录任务内并发传输的文件数（1=顺序）；同时受 `--max-outbound - 1` 约束 |
| `--order-by <name\|size\|mtime>` | 枚举 | name | 目录任务内文件执行顺序（name=相对路径升序） |
| `--order-desc` | 开关 | 关 | 按 `--order-by` 降序排列 |
| `--ftp-host <host>` | IP/主机名 | — | FTP 服务器地址；存在 `--ftp-*` 任务时必填 |
| `--ftp-port <port>` | 1~65535 | 21 | FTP 控制端口 |
| `--ftp-user <user>` | 非空字符串 | anonymous | FTP 登录用户名 |
| `--ftp-password <pass>` | 字符串 | 匿名时 anonymous，否则空 | FTP 登录密码 |
| `--ftp-timeout <sec>` | 1~3600 | 30 | FTP 控制/数据连接与空闲超时 |
| `--ftp-upload <local[=remote]>` | 可重复 | — | 上传单个本地文件；`remote` 缺省为源文件名 |
| `--ftp-download <remote[=local]>` | 可重复 | — | 下载单个远端文件；`local` 缺省为当前目录下的远端文件名 |
| `--ftp-upload-dir <local[=remote]>` | 可重复 | — | 递归上传本地目录；`remote` 缺省为本地目录名 |
| `--ftp-download-dir <remote[=local]>` | 可重复 | — | 递归下载远端目录；`local` 缺省为远端目录名 |
| `--ftp-upload-list <file>` | 可重复 | — | 批量上传清单，每行 `本地=远端`（空行与 `#` 注释忽略） |
| `--ftp-download-list <file>` | 可重复 | — | 批量下载清单，每行 `远端=本地` |
| `--ftp-upload-resume` | 开关 | 关 | 远端残片小于本地时按 `REST` 续传（仅上传） |
| `--ftp-delete` | 开关 | 关 | 目录任务镜像删除对端多余文件（仅 `--ftp-*-dir`） |
| `--ftp-active` | 开关 | 关 | 主动模式（`PORT`/`EPRT`），与 TLS 互斥 |
| `--ftp-tls` | 开关 | 关 | 显式 FTPS（`AUTH TLS` + `PBSZ 0` + `PROT P`） |
| `--ftp-tls-implicit` | 开关 | 关 | 隐式 FTPS（连接即握手，未指定端口时默认 990） |
| `--ftp-tls-insecure` | 开关 | 关 | 不校验证书（仅调试用，需配合 TLS 模式） |
| `--ftp-ca <pem>` | 文件路径 | — | 追加受信 CA 证书文件（需配合 TLS 模式） |

约束（违反时退出码 1）：

- `--max-inbound + --max-outbound ≤ --max-threads ≤ 20`；
- `--listen-port 0` 且没有任何任务；
- 同一批任务中多个 `pull` / `pull-dir` 指向同一本地目标；
- `--op` 与 `--send`/`--pull`/`--send-dir`/`--pull-dir` 同时出现；
- `--ftp-upload`/`--ftp-download`/`--ftp-upload-dir`/`--ftp-download-dir`/`--ftp-*-list` 未提供 `--ftp-host`，或与 `--op` 同时出现；
- `--ftp-tls` 与 `--ftp-tls-implicit` 同时出现，或 `--ftp-tls-insecure`/`--ftp-ca` 未配合 TLS 模式；
- `--ftp-active` 与任一 TLS 模式同时出现；
- `--ftp-delete` 未与 `--ftp-upload-dir`/`--ftp-download-dir` 同用；
- `--ftp-upload-dir` 的本地目录不存在，或 `--ftp-*-list` 指定的清单文件不可读；
- 目录任务（`--send-dir`/`--pull-dir`）与 `--proto 1` 同时使用；
- `--parallel-blocks > 1` 与 `--proto 1/2` 同时使用，或取值超出 1~64；
- `--exclude`/`--include` 在没有任何 `--send-dir`/`--pull-dir` 时使用，或规则为空；
- `--sync-hash` 未与 `--pull-dir` 或 `--send-dir --remote-check` 同用；
- `--remote-check` 未与 `--send-dir` 同用；
- `--delete` 未与 `--pull-dir` 或 `--send-dir --remote-check` 同用；
- `--dry-run` 未与 `--delete` 同用；
- `--dir-parallel` 取值超出 1~16，或未与 `--send-dir`/`--pull-dir` 同用；
- `--order-by` 取值不是 `name`/`size`/`mtime`，或 `--order-by`/`--order-desc` 未与 `--send-dir`/`--pull-dir` 同用；
- `--limit-rate-dir` 不符合 `<dir>=<bytes>`、`dir` 为绝对路径/含 `..`/为空、`bytes` 非正，或未与 `--send-dir`/`--pull-dir` 同用。

---

## 5. 开机自启动与后台常驻

三个平台共用一套语义：开机即起、无界面、异常退出自动重启，并可用 `--autostart-status`
查询「是否安装 / 是否在运行 / 端口是否真的在响应」。

也可以用一条命令开关（等价于下面的 install/uninstall/status）：

```powershell
.\FileServer.exe --autostart on      # 注册并立即启动（Windows 服务 / systemd 单元）
.\FileServer.exe --autostart off     # 停止并卸载
.\FileServer.exe --autostart status  # 查询状态
```

网页控制台顶部节点栏有「开机自启」勾选框（仅 Windows / Linux 显示，Android 由 APK 自带机制负责），
勾选即执行同样的注册，状态文字直接显示「运行中 / 未运行」，悬停可看服务名与详情。

### 5.1 Windows：注册为 SCM 服务

```powershell
# 管理员权限；按当前参数注册并立即启动
.\FileServer.exe --install-autostart --store-dir D:\share --http-port 9601

# 自定义服务名：同一台机器可并存多个实例（端口需错开）
.\FileServer.exe --install-autostart --service-name FileServer2 --http-port 9602

# 状态检查 / 卸载
.\FileServer.exe --autostart-status
.\FileServer.exe --uninstall-autostart --service-name FileServer2
```

- 注册为 Windows 服务：启动类型「自动（延迟）」，失败后按 5s / 10s / 30s 自动重启；
- 服务没有控制台，安装时会自动补
  `--log-file <exe 同级>\logs\fileserver.log --log-max-size 10485760 --log-max-files 5`；
- 未显式给 `--store-dir` 时，安装时固化为当前目录的绝对路径（服务的工作目录是 System32）；
- 服务模式由 SCM 以 `--service-run` 拉起同一个可执行文件，参数全部来自服务定义，可随时用
  `sc qc <服务名>` 查看；
- 安装/卸载/查询需要管理员权限；之后可用 `net start <服务名>` / `net stop <服务名>` 手动控制。

### 5.2 Linux / ARM64：systemd 单元

```bash
sudo ./FileServer --install-autostart --store-dir /srv/share --http-port 9601
./FileServer --autostart-status
sudo ./FileServer --uninstall-autostart
```

- root 写系统级单元 `/etc/systemd/system/fileserver-fileserver.service`（`WantedBy=multi-user.target`）；
  普通用户写用户级单元 `~/.config/systemd/user/…`（`WantedBy=default.target`，并尝试
  `loginctl enable-linger`，保证不登录也随开机启动）；
- 单元固定 `Restart=always`、`RestartSec=3`、`TimeoutStopSec=30`，异常退出 3 秒后自动重启；
- ARM64（树莓派、ARM 服务器、国产 ARM 板）与 x86_64 完全一致：systemd 托管同一个可执行文件，
  无需单独的自启动实现；
- 改端口/目录等参数后要重装：直接编辑单元里的 `ExecStart`，再
  `systemctl daemon-reload && systemctl restart fileserver-fileserver`；或重新执行一次
  `--install-autostart`（会覆盖同名单元）。端口保持默认的 9600/9601，改了之后对端存的种子地址、
  浏览器书签都要跟着改；
- 查看运行日志：`journalctl -u fileserver-fileserver -f`（用户级加 `--user`）。

### 5.3 Android：开机广播 + 前台服务（headless APK）

`android/headless` 不再依赖界面，服务宿主是 Qt 的 `QtService`：

| 组件 | 作用 |
|---|---|
| `BootReceiver` | 接收 `BOOT_COMPLETED` / `MY_PACKAGE_REPLACED`，在后台拉起服务 |
| `KeepAliveService` | 前台服务常驻通知，把进程钉在前台服务优先级，避免被当作缓存应用冻结 |
| `ServerService`（QtService） | 承载 native `main()`，不需要 Activity，因此 Android 10+ 也能后台启动 |
| `WatchdogReceiver` | 15 分钟一次闹钟，端口不可用就重新拉起服务并续约下一次检查 |

- Android 没有「安装完成即运行」的官方通道：首次需一次触发（安装后开机、应用更新或点一次图标），
  之后开机自动恢复，被 ROM 清理后由看门狗重新拉起；
- `ServerService` 的 `onCreate()` 不能直接跑 native `main()`：`QtService` 会同步加载 so 并执行
  `main()`，卡在 Android 主线程上会弹出「应用无响应」；实现里把 Qt 启动放到独立线程
  （`fs-qt-main`），`onCreate()` 立即返回，主线程只负责服务生命周期；
- 启动参数写在 `AndroidManifest.xml` 中 `ServerService` 的 `android.app.arguments`：
  `--listen-port 9600 --http-port 9601 --store-dir /sdcard/FileServer`（改端口/目录改这里）；
- 节点名以配置为准：`--node-name` 只在首次生成 `<store-dir>/.fileserver/node.json` 时生效，
  之后改名请在网页顶部直接改，或改这个文件（重装 APK、改 manifest 都不会覆盖它）；
- 首次点开图标会申请存储权限，并引导把应用加入电池优化白名单
  （`REQUEST_IGNORE_BATTERY_OPTIMIZATIONS`，只询问一次）；
- 状态检测：通知栏常驻显示 `http://<IP>:9601/ · 开机自启已启用`，
  服务未起来时显示「服务启动中」；
- 构建：`./build-android.sh --variant headless --abi arm64-v8a`，产物在
  `bin/headless/FileServer-arm64-v8a-debug.apk`。

### 5.4 部署后的状态校验

先看统一的自检入口，再对照平台原生命令：

```powershell
# Windows：是否安装 / 是否在运行 / 9600、9601 是否真的在响应
.\FileServer.exe --autostart-status
sc query FileServer                          # STATE 应为 RUNNING
```

```bash
# Linux / ARM64
systemctl is-enabled fileserver-fileserver   # 期望 enabled
systemctl is-active  fileserver-fileserver   # 期望 active
./FileServer --autostart-status
journalctl -u fileserver-fileserver -n 20    # 看最近日志有无异常退出
```

```bash
# Android（USB 调试）
adb shell dumpsys activity services com.fileserver.app | grep -E "ServiceRecord|isForeground"
adb logcat -d | grep -iE "ANR in com.fileserver|FATAL EXCEPTION"   # 应为空
```

自检通过后，再从另一台机器确认局域网可访问：
`curl http://<本机IP>:9601/api/state`（应返回该节点的 `node.sn` 与 `peers`）。

---

## 6. 退出码

| 码 | 含义 |
|---|---|
| 0 | 全部任务成功（含幂等跳过）；或纯服务模式被正常 Ctrl+C 结束 |
| 1 | 参数错误 / 端口绑定失败 / `store-dir` 不可用 / 日志文件不可写 |
| 2 | 连接失败、连接超时 |
| 3 | 对端拒绝（`not_found` / `exists` / `bad_request` / `io_error` 等） |
| 4 | 本地文件错误（源不存在、目标不可写、磁盘空间不足） |
| 5 | 完整性校验失败（SHA-256 不一致等） |
| 6 | 传输空闲超时 |
| 7 | 网络中断 / 被对端关闭 |
| 8 | 对端繁忙（`busy` / `busy_file`），重试后仍失败 |
| 9 | 对端配额不足（`quota_exceeded`），不重试 |

多任务按提交顺序返回第一个失败任务的退出码；全部成功返回 0。

---

## 7. 日志与脚本解析

日志写 stdout（错误信息写 stderr），因此**重定向时必须同时收 stderr**：

```powershell
.\FileServer.exe --listen-port 9600 --store-dir D:\share *> D:\logs\server.log
```

关键行（行首带时间戳与会话前缀，解析时匹配标签本身即可，不要锚定行首）：

```
[21:58:52.617] [S:7ea0fd2d] [FILE_DONE] sid=7ea0fd2d op=push file=assets/a.mp4 size=10485760 status=ok sha256=...
[21:58:52.618] [S:7ea0fd2d] [LIST_DONE] sid=7ea0fd2d op=list dir=assets files=42 status=ok
[22:00:05.211] [T:01] [DIR_DONE] op=pull-dir files=42 ok=40 skipped=2 failed=0 dir=assets
[22:00:57.670] [L] [SUMMARY] tasks=3 ok=2 failed=1 skipped=0 bytes=20971520 elapsed=4.82s exit=3
```

- `op` 取 `push` / `pull`（服务端的视角：`push` 表示对端推给我）。
- `status` 取 `ok` / `failed` / `skipped`。
- `file` 字段保留空格，取值到下一个 ` key=` 或行尾。
- `[DIR_DONE]` 是目录任务汇总：`op` 取 `push-dir` / `pull-dir`，`files` 为展开后的文件数，
  `ok`/`skipped`/`failed` 为逐文件结果；**`dir=` 永远在行尾**，目录名含空格时按 `dir=(.*)$` 取剩余部分。
- `[LIST_DONE]` 是服务端清单结果：`files` 为返回的条目数，`status=failed` 时带 `code=`。
- 目录任务在 `[SUMMARY]` 中计 1 个 `tasks`，其内部文件分别计入 `ok`/`skipped`/`failed`。
- 进度行仅在 stdout 是 TTY 时启用 `\r`；重定向后改为每 10% 一行。
- 块级续传时额外输出一行自定义 INFO 日志（不影响既有解析）：

```
[22:01:12.004] [S:7ea0fd2d] 块级续传：已完成 12/64 块（12.0 MiB），本次接收 52.0 MiB
[22:01:12.005] [S:7ea0fd2d] 续传决策：offset=12582912（12.0 MiB）
```

- 启用 `--auth-key` 后会多出鉴权相关日志（同样不影响既有解析）：

```
[22:00:59.001] [S:7ea0fd2d] 鉴权通过：HMAC-SHA256
[22:00:59.002] [T:1] [WARN] 对端未启用鉴权，本次连接未做校验
[22:00:59.003] [S:7ea0fd2d] [WARN] [unauthorized] 鉴权失败：密钥不匹配
```

### PowerShell 解析

```powershell
# 逐个文件结果
$rows = Select-String -Path D:\logs\server.log -Pattern '\[FILE_DONE\]' | ForEach-Object {
    $kv = @{}
    foreach ($m in [regex]::Matches($_.Line, '(?:^|\s)(\w+)=(.+?)(?=\s\w+=|$)')) {
        $kv[$m.Groups[1].Value] = $m.Groups[2].Value
    }
    [pscustomobject]$kv
}
$rows | Where-Object status -ne 'ok' | Format-Table

# 汇总
$line = (Select-String -Path D:\logs\server.log -Pattern '\[SUMMARY\]').Line
if ($line -match 'tasks=(\d+) ok=(\d+) failed=(\d+) skipped=(\d+) bytes=(\d+) elapsed=([\d.]+)s exit=(\d+)') {
    "tasks=$($matches[1]) failed=$($matches[3]) exit=$($matches[7])"
}

# 进程退出码
.\FileServer.exe --listen-port 0 --host 127.0.0.1 --send .\a.bin=a.bin
"exit=$LASTEXITCODE"
```

### JSON 日志解析

加 `--log-json` 后不需要正则，直接逐行 `ConvertFrom-Json`：

```powershell
Get-Content D:\logs\server.ndjson | ForEach-Object {
    $e = $_ | ConvertFrom-Json
    if ($e.event -eq 'file_done' -and $e.status -ne 'ok') { $_ }
}
# 汇总事件
(Get-Content D:\logs\server.ndjson | ForEach-Object { $_ | ConvertFrom-Json } |
    Where-Object event -eq 'summary')
```

> `--log-file` 会关闭控制台输出，因此 `*>` 重定向可与它同时使用，但文件里只会有一份日志。

---

## 8. 传输可靠性

1. **帧级 CRC32 + 文件级 SHA-256**：任何数据帧校验失败立即判 `hash_mismatch`，不会提交半成品。
2. **续传**：接收方把数据写入 `<目标>.part`，每 2 秒或每 16 MiB 更新 `<目标>.part.meta`
   （v3：`size` / `sha256` / `verified` / `block` / `blocks`）。续传时先校验元数据与请求的
   `size`/`sha256` 一致；v3 按位图只补缺失块，v1/v2 从 `verified` 偏移继续；不一致则丢弃 `.part` 从 0 开始。
3. **原子提交**：接收完成后 `fsync` → 校验 SHA-256 → 重命名为最终文件，并删除 `.part.meta`。
4. **文件写锁**：同一最终路径的写操作互斥——进程内 `QSet` + 跨进程 `QLockFile`（锁文件在 `<store-dir>/.locks`），冲突返回 `busy_file`（可重试）。
5. **路径沙箱**：默认只接受 `store-dir` 内的相对路径，拒绝绝对路径、`..` 和符号链接逃逸。
6. **超时与心跳**：连接/空闲超过 `--timeout` 即断开；长时间校验期间发送 `beat`。

---

## 9. 并发模型

- 主线程只做 accept 与编排；入站池（默认 16）与出站池（默认 4）隔离，
  任一侧的洪峰都不会饿死另一侧。
- 「20 线程」指工作线程；主线程与 Qt 内部线程不计入，因此进程总线程数会略高于 20。
- 入站超过 `--max-inbound` 时立即返回 `error{busy}`，不排队；客户端对 `busy`
  按 `--retries` 指数退避重试。
- 同一连接只承载一个方向、一个任务；需要同时推拉时开多个连接。

---

## 10. 测试

测试脚本只依赖 Python 3 标准库，服务端日志一律落文件。

```powershell
# P1 单元测试（Qt Test，构建 tests/p1test.pro 后运行）
cd fileserver\tests
qmake p1test.pro ; mingw32-make -j8
.\bin\P1Test.exe

# P22 单元测试（手写 CHECK 框架，内置 C++ FTP 测试服务器）
qmake p22unittest.pro ; mingw32-make -j8
.\bin\P22UnitTest.exe

# P2 端到端（v2/v1、续传、并发上限、busy_file、优雅退出）
python fileserver\tests\p2test.py

# P3 出站任务与调度
python fileserver\tests\p3test.py

# P4 故障注入与并发
python fileserver\tests\p4test.py

# P5 压测：20 并发 + 资源采样 + 中断续传
python fileserver\tests\p5soak.py --minutes 1 --workers 20    # 冒烟
python fileserver\tests\p5soak.py --minutes 30 --workers 20   # 长跑

# P6 目录同步（递归推送/拉取、增量跳过、错误码）
python fileserver\tests\p6test.py

# P7 块级位图续传（空洞续传、跨块校验、位图损坏、v2 降级）
python fileserver\tests\p7test.py

# P8 握手鉴权（正确/错误密钥、跳过握手、nonce 随机、叠加续传与目录同步）
python fileserver\tests\p8test.py

# P9 限速与配额（实测吞吐、不限速回归、配额拒收/记账/启动扫描、三特性叠加）
python fileserver\tests\p9test.py

# P10 细粒度限速与目录配额（单连接限速、叠加、目录配额、周期校准）
python fileserver\tests\p10test.py

# P11 结构化 JSON 日志（NDJSON 事件、文件落盘、文本回归、文件名转义）
python fileserver\tests\p11test.py

# P12 日志轮转与字段裁剪（整行滚动、保留份数、重启即滚动、字段白名单）
python fileserver\tests\p12test.py

# P13 跨进程文件锁（多实例同目标互斥、不同目标并行、强杀接管、.locks 隔离、开关）
python fileserver\tests\p13test.py

# P14 块级多段并行（par 协商、跨块交织、未协商仍拒绝乱序、并行下发、中断续传）
python fileserver\tests\p14test.py

# P15 目录同步增强（glob 过滤、size+mtime/哈希增量、符号链接策略、清单可选字段）
python fileserver\tests\p15test.py

# P16 send-dir 远端差异比对（--remote-check、mtime 回写、哈希判定、强制全量、v2 兼容）
python fileserver\tests\p16test.py

# P17 目录镜像删除同步（--delete、op=delete、远端/本地多余删除、过滤保护、幂等）
python fileserver\tests\p17test.py

# P18 镜像模式完善（--dry-run、op=rmdir 空目录清理、DELETE_PLAN、非空目录保留）
python fileserver\tests\p18test.py

# P19 目录任务并发（--dir-parallel、会话重叠、统计、镜像删除、fail-fast）
python fileserver\tests\p19test.py

# P20 统一线程预算与传输顺序（--order-by/--order-desc、max-outbound 收敛、send/pull 排序）
python fileserver\tests\p20test.py

# P21 目录级限速（--limit-rate-dir、最长前缀、并发共享、与单任务限速取更严者）
python fileserver\tests\p21test.py

# P22 FTP 客户端单文件上下传（匿名/账号密码、EPSV/PASV、REST 续传、覆盖保护、限速）
python fileserver\tests\p22test.py

# P23 FTP 目录同步/上传续传/FTPS/主动模式（目录递归、镜像删除、清单批量、MLSD 回退、FTPS）
python fileserver\tests\p23test.py
```

> `p23test.py` 的 FTPS 用例需要 OpenSSL 1.1 运行时与 `openssl` 命令；缺失时会自动跳过并给出原因，
> 可通过环境变量 `P23_OPENSSL_DIR` 指定包含 `libssl-1_1-x64.dll`/`libcrypto-1_1-x64.dll` 的目录。

`p5soak.py` 会在工作目录（默认临时目录，可用 `--work-dir` 指定）输出
`server.log` 与 `report.json`，并断言：RSS 末段不显著高于基线、线程数不超上限且
不随时间增长、句柄无泄漏、最终文件 SHA-256 一致、中断后按 `.part.meta` 续传。

---

## 11. 已知限制

- 默认明文传输、无鉴权/加密，只建议在可信局域网使用；`--auth-key` 只做身份校验，
  不加密数据，需要机密性请叠加 VPN（TLS 见后续扩展）。
- 单连接单向；不支持在同一连接上多路复用。
- 文件写锁只覆盖「正在写入的目标路径」：进程内 + 跨进程（`<store-dir>/.locks`），不提供整库排他，也不对读加锁；`--no-ipc-lock` 可关闭跨进程层。
- 续传分两级：v3 为块级位图（最小 1 MiB、每文件最多 16384 块，可保留空洞），v1/v2 对端退化为顺序前缀续传。
- 块级多段并行（`--parallel-blocks`）只改变单会话内的发送顺序，不增加连接数；单连接带宽已饱和时收益有限。未收满的块中断后仍从头重发。
- 文件索引只在启动时扫描一次；运行期间其它进程写入 `--store-dir` 的文件不会自动登记。命中索引不比较内容，需要覆盖请加 `--overwrite`。
- 目录同步默认逐文件顺序传输（`--dir-parallel 1`），加 `--dir-parallel n` 后单个目录任务内可并发 n 个文件，并发窗口仍受 `--max-outbound - 1` 约束；目录任务总速率可用 `--limit-rate-dir` 按子树约束。`--pull-dir` 与 `--send-dir --remote-check` 会在传输前做增量比对（后者额外一次 `op=list` 往返）；默认按 size+mtime（容差 2 秒）判定，`--sync-hash` 才比较内容且需要服务端为每个文件计算 SHA-256，大目录会明显变慢。
- `--remote-check` 的 mtime 判据依赖源文件时间戳；需要严格一致时用 `--sync-hash`。远端 mtime 回写需要新版本服务端，旧服务端退化为按 `size` 判定。
- `--delete` 不可恢复：只删普通文件（目录与符号链接拒绝）；删除后清理因之变空的目录，非空目录与同步根保留；`--send-dir` 侧依赖 `--remote-check` 的比对结果，`--overwrite` 时不执行任何删除；旧服务端不支持 `op=delete`/`op=rmdir` 时分别降级为失败与告警。`--dry-run` 只预览删除，传输仍会执行。
- `--follow-links` 不做符号链接环检测，自引用链接可能导致枚举重复。
- 端口占用、`store-dir` 不可写等启动错误只在启动时检查一次。
- `--limit-rate` 是进程级全局上限，`--limit-rate-task` 是单连接/单任务上限，两者叠加取更严者；桶容量 1 秒额度，短时可突发。`--limit-rate-dir` 是**每个目录任务内、按规则共享**的上限，多个目录任务各持自己的桶（不是跨任务全局）；三个限速器叠加时取更严者。
- 配额只统计最终文件逻辑大小：启动扫描一次、运行期累加本进程入站提交，并由 `--quota-refresh` 周期校准；两次校准之间的外部写入/删除不会立即反映，`.part` 不计入。配额为预检式软限制，传输期间磁盘被外部写满仍可能返回 `no_space`（退出码 4）。
- `--log-file` 为单文件同步追加，默认不轮转（用 `--log-max-size` 开启），不压缩；它与 `--log-json` 下都不输出 `\r` 进度行，且控制台完全静默。
- 轮转只按大小、按整行执行，不做时间轮转与压缩；单行超过上限时该行仍完整写入，文件可短暂超限。
- FTP 默认是**明文客户端**；需要加密时显式开启 `--ftp-tls`/`--ftp-tls-implicit`，但 FTPS 依赖 Qt 5.15 的 OpenSSL 1.1 运行时，缺失时任务快速失败为 `tls_unavailable`。主动模式（`--ftp-active`）与 TLS 互斥。FTP 没有哈希：上传「同大小即跳过」与 `--ftp-upload-resume` 续传都是启发式；不支持 `--exclude`/`--include` 与 `--remote-check`。下载续传依赖服务端 `REST`。
- 网页版同样明文、免鉴权，只建议在可信局域网使用；功能限于浏览/下载/上传（无删除、新建目录、重命名），不支持 Range 断点续传与多请求复用连接。上传不生成 `.part.meta`，中断后需整文件重传；网页版端口被占用只告警，不阻断协议服务。
