# CarrierVision 载具视觉检测系统

CarrierVision 是专为工业自动化生产线设计的载具轮位视觉检测上位机系统，基于 Qt 6 (C++ / QML) 开发。通过内置的 FTP 服务与 TCP 数据服务，接收各工位相机的拍摄图像与算法测量数据，实现多视角实时监控、公差超差报警与历史追溯。

---

## 通信机制说明

系统采用 **“图像走 FTP + 数据走 TCP”** 的双通道机制：
- **FTP**：客户端将检测图像上传至服务端归档目录。
- **TCP**：客户端以 **NDJSON（每条 JSON 报文以 `\n` 换行符结尾）** 格式推送批次测量数据。
- **关联规则**：FTP 图像文件名与 TCP 数据中的 `imageName` 保持一致即可完成自动绑定。两者上传先后顺序不限（服务端支持自动缓存与异步匹配）。

---

## TCP 数据通信协议

### 1. 传输规范
- **协议**：TCP 长连接，UTF-8 编码。
- **分包机制**：**每条 JSON 报文末尾必须以换行符 `\n` 结尾**。
- **端口**：默认为 `9000`（可在系统配置中自定义）。

### 2. 请求报文格式 (Client -> Server)

```json
{
  "requestId": "52fa1f4e-59e8-4cb8-813c-cd315f26fc49",
  "carrierId": 34,
  "timestamp": "20261116_142451",
  "wheels": [
    {
      "wheelId": 9,
      "cameraId": 5,
      "minValue": 118.632,
      "maxValue": 151.107,
      "baseValue": 155.000,
      "deviation": -3.893,
      "result": "OK",
      "imageName": "CARRIER_34_20261116_142451_cam05_118.6_151.1_155.0_-3.9_OK.jpg"
    },
    {
      "wheelId": 1,
      "cameraId": 1,
      "minValue": 117.8,
      "maxValue": 118.4,
      "baseValue": 120.0,
      "deviation": -1.6,
      "result": "NG",
      "imageName": "CARRIER_34_20261116_142451_cam01.jpg"
    }
  ]
}
```
*(注：网络发送时必须压缩为单行，并在末尾附加 `\n` 换行符)*

#### 字段说明

**根对象：**
| 字段 | 类型 | 必填 | 范围 / 格式 | 说明 |
| :--- | :--- | :---: | :--- | :--- |
| `carrierId` | int | 是 | `1 ~ 50` | 载具编号 |
| `wheels` | array | 是 | 长度 `1 ~ 32` | 轮测量数据列表（包含驱动轮和走行轮） |
| `timestamp` | string | 否 | `yyyyMMdd_HHmmss` 或 ISO 8601 | 测量时间（缺省时为当前系统时间）；不得晚于服务器时间 10 分钟，也不得早于数据保留天数，否则拒收 |
| `requestId` | string | 否 | 最长 128 字符 | 幂等请求唯一标识 |

**`wheels` 数组项：**
| 字段 | 类型 | 必填 | 范围 / 格式 | 说明 |
| :--- | :--- | :---: | :--- | :--- |
| `wheelId` | int | 是 | `1 ~ 16` | 轮位，1～8 为走行轮，9～16 为驱动轮；界面按同一轮位显示，见下表 |
| `cameraId` | int | 否 | `1 ~ 12`（默认 1） | 对应工位相机号（同一批次内 `cameraId:wheelId` 唯一） |
| `minValue` | number | 是 | 有限数值 | 最小实测值 (mm) |
| `maxValue` | number | 是 | 有限数值 | 最大实测值 (mm) |
| `baseValue` | number | 是 | 有限数值 | 基准值 (mm) |
| `deviation` | number | 是 | 有限数值 | 偏差值 (mm) = `maxValue - baseValue`，由视觉端计算；服务端按上报值原样保存，不重算 |
| `result` | string / int | 是 | `"OK"`/`"NG"` 或 `1`/`0` | 检测判定结果（任一轮 NG 即触发报警） |
| `imageName` | string | 是 | 最长 512 字符；文件名部分不超过 240 字符，图片扩展名 | 关联的图像文件名（须与 FTP 上传文件名一致）。只应填写文件名；若带路径（如 `D:\cam\a.png`），服务端只取文件名并记录告警；为空、以 `.` 开头、不是图片扩展名或文件名超过 240 字符时拒收 |

四个测量字段必须是 JSON 数值（不能是字符串或 `null`），缺任一字段时整条报文拒收，错误应答指明缺少的字段，例如 `轮 9: 缺少字段 deviation`。界面按两位小数显示，数据库保存上报的原值。

走行轮（轮位 1～8，相机 1～4 拍摄）只做缺陷判定，不是测量：报文仍按上表校验，但服务端只保存 OK/NG，不保存四个测量值（最小/最大/偏差存空，`distance`、`dist_norm` 存 0）。界面、报警、导出与 CSV 归档中这些轮的测量项一律显示“—”或留空，旧记录里的 0 同样不显示为测量值。

**旧协议过渡兼容**：升级前的视觉端发送 `actualDistance` / `baseDistance` / `lowerTolerance`。某个轮项完全没有四个新字段而带 `actualDistance` 时，服务端仍然接收：最小值 = 最大值 = `actualDistance`，基准值 = `baseDistance`，偏差值为空（界面显示“—”），并在日志中告警“使用旧协议字段”。只带部分新字段的轮项按新协议校验并拒收。视觉端应尽快升级到新字段，该兼容将在全部现场升级后移除。

**入库与历史数据**：`record` / `alertrecord` 增加 `min_value`、`max_value`、`deviation` 三列（升级时自动加列，不回填旧数据）；基准值写入原有的 `dist_norm`，`distance` 继续写入最小值，供旧的读取方使用。升级前的记录在界面上最小 / 最大实测都显示为原来的实测间距，偏差值显示为“—”。

#### 轮位与轮系

`wheelId` 就是现场轮位，界面、数据库 `wheel_id`、查询键、统计分组和导出全部直接使用它，不做任何偏移换算。轮位 1～8 为走行轮，9～16 为驱动轮；界面名称为“轮位N/走行轮N”或“轮位N/驱动轮(N-8)”。

| TCP `wheelId` / 数据库 `wheel_id` / 轮位 | 物理轮 | 界面名称 |
| :--- | :--- | :--- |
| 1 | 走行轮1 | 轮位1/走行轮1 |
| 2 | 走行轮2 | 轮位2/走行轮2 |
| 3 | 走行轮3 | 轮位3/走行轮3 |
| 4 | 走行轮4 | 轮位4/走行轮4 |
| 5 | 走行轮5 | 轮位5/走行轮5 |
| 6 | 走行轮6 | 轮位6/走行轮6 |
| 7 | 走行轮7 | 轮位7/走行轮7 |
| 8 | 走行轮8 | 轮位8/走行轮8 |
| 9 | 驱动轮1 | 轮位9/驱动轮1 |
| 10 | 驱动轮2 | 轮位10/驱动轮2 |
| 11 | 驱动轮3 | 轮位11/驱动轮3 |
| 12 | 驱动轮4 | 轮位12/驱动轮4 |
| 13 | 驱动轮5 | 轮位13/驱动轮5 |
| 14 | 驱动轮6 | 轮位14/驱动轮6 |
| 15 | 驱动轮7 | 轮位15/驱动轮7 |
| 16 | 驱动轮8 | 轮位16/驱动轮8 |

例如：上报 `wheelId: 1` 是走行轮1，显示“轮位1/走行轮1”；上报 `wheelId: 9` 是驱动轮1，显示“轮位9/驱动轮1”。两种轮系的报文结构相同。相机号由客户端独立上报；一张图可关联多个轮，不能根据相机号推导轮位。

查询选择器、快捷搜索“轮位1”直接查询轮位 1；“驱动轮1”查询轮位 9，“走行轮1”查询轮位 1。内部跨页跳转传轮位，0 表示不筛选轮位。客户端负责保存并使用测量基准，本软件不提供基准标定或远程下发入口。旧版本保存在 `carrier_wheel_norm` 中的本地基准配置保留，不参与检测判定。

### 3. 响应报文格式 (Server -> Client)

服务端处理完每条报文后均返回单行响应（以 `\n` 结尾）：
- **成功**：
  ```json
  {"status":"OK","carrierId":3,"wheelCount":2}
  ```
- **失败**：
  ```json
  {"status":"ERROR","message":"错误原因说明"}
  ```

### 4. 连接约束
- 单条报文最长 64 KB，超过即断开连接；
- 连接 5 分钟内无任何数据即被服务端断开（客户端可按需重连，或定期发送报文）；
- 客户端须读取响应：未读取的响应积压超过 1 MB 时断开连接；
- 服务器存储空间低于停止阈值时，返回 `服务器存储空间不足，暂停接收数据`，客户端应稍后重发（建议携带 `requestId`，重发不会重复入库）。

---

## FTP 图像传输与命名规范

### 1. 传输要求
- **协议**：标准 FTP（支持主动模式 PORT 与被动模式 PASV/EPSV），默认端口 21。
- **被动端口**：默认 `50000 ~ 50100`，现场防火墙需放行控制端口与该范围（可通过 `ftp/passivePortMin`、`ftp/passivePortMax` 修改）。
- **登录保护**：同一来源 IP 10 分钟内登录失败 10 次，封禁 15 分钟（新连接返回 `421`）。
- **存储保护**：服务器存储空间低于拒收阈值时，`STOR` 返回 `452 Insufficient storage space`，客户端应稍后重传。
- **支持格式**：标准图片格式（`.png`、`.jpg`、`.jpeg`、`.bmp`、`.tiff` 等）。
- **文件校验**：单文件小于 512MB；JPEG/PNG/BMP 会检查文件是否完整（截断的文件返回 `451` 拒收）；同名且内容相同的文件视为幂等重传，同名但内容不同自动保存为带版本后缀的文件（如 `_v2`），并关联到随后引用该文件名的批次。
- **目录**：建议直接上传到 FTP 根目录；上传到子目录同样可以被正确关联与清理。传到根目录的图片由服务端按接收日期存入 `yyyy-MM-dd` 子目录（如 `images/2026-09-12/`），避免单个目录累积数十万文件后 Windows 新建文件和浏览变慢；关联只看文件名，客户端无需改动。同名版本化（`_v2`）在当天子目录内判断。客户端自行指定的子目录保持不变。需要恢复全部存放在根目录的旧行为时，将 `system_config` 中 `ftp/dateSubdirectories` 设为 `false` 并重启 FTP 服务。

### 2. 文件命名规范
系统不从文件名解析业务数据，**仅依靠文件名与 TCP 数据中的 `imageName` 进行比对绑定**。

- **匹配原则**：FTP 上传的文件名必须与 TCP 报文中对应轮项的 `imageName` 完全一致（不区分大小写）。
- **多轮共图**：一个相机拍摄覆盖多个轮时，TCP 报文中的多个轮直接指定同一个 `imageName`，FTP 仅需上传一张图片。
- **推荐命名规范**：
  ```text
  走行轮（轮位 1～8）：CARRIER_{架号}_{时间}_cam{相机号:02d}.jpg
  驱动轮（轮位 9～16）：CARRIER_{架号}_{时间}_cam{相机号:02d}_{最小值}_{最大值}_{基准}_{偏差}_{结果}.jpg
  ```
  **示例**：
  - 载具 34、相机 1（走行轮）：`CARRIER_34_20261116_142451_cam01.jpg`
  - 载具 34、相机 5（驱动轮）：`CARRIER_34_20261116_142451_cam05_118.6_151.1_155.0_-3.9_OK.jpg`

  驱动轮文件名中的测量值只为便于人工辨认，服务端不解析，测量值以 TCP 报文为准。文件名中的 `.`、负号 `-` 和多段 `_` 都按普通字符参与匹配。
- **文件名长度**：Windows（NTFS）单个文件名最长 255 字符，服务端提交上传时还会临时追加 `.cv-pending`（11 字符），同名不同内容时追加 `_v2` 等后缀，因此**文件名（含扩展名）不得超过 240 字符**。超长的文件名在 FTP `STOR` 时返回 `553 File name too long.`，在 TCP `imageName` 中则整条报文拒收，并在日志中记录“文件名过长”。数据查询与报警记录中较长的文件名中间省略显示，鼠标悬停可查看完整文件名。

---

## 客户端对接示例

### Python 快速对接
```python
import socket, json, ftplib, time

HOST, FTP_PORT, TCP_PORT = "127.0.0.1", 21, 9000
TIMESTAMP = time.strftime("%Y%m%d_%H%M%S")  # 须接近服务器时间（不超前 10 分钟、不早于保留期）
IMAGE_NAME = f"CARRIER_3_{TIMESTAMP}_cam01.png"  # 驱动轮可在相机号后追加 _最小值_最大值_基准_偏差_结果

# 1. 上传图片至 FTP
ftp = ftplib.FTP()
ftp.connect(HOST, FTP_PORT)
ftp.login("agc", "123456")  # 内置默认账户，现场请在系统设置中修改
ftp.set_pasv(True)
with open("local_cam01.png", "rb") as f:
    ftp.storbinary(f"STOR {IMAGE_NAME}", f)
ftp.quit()

# 2. 通过 TCP 发送测量数据 (末尾以 \n 结尾)
payload = {
    "carrierId": 3,
    "timestamp": TIMESTAMP,
    "wheels": [
        {"wheelId": 1, "cameraId": 1, "minValue": 124.9, "maxValue": 125.4, "baseValue": 120.0, "deviation": 5.4, "result": "OK", "imageName": IMAGE_NAME},
        {"wheelId": 2, "cameraId": 1, "minValue": 117.2, "maxValue": 117.8, "baseValue": 120.0, "deviation": -2.2, "result": "NG", "imageName": IMAGE_NAME}
    ]
}

with socket.create_connection((HOST, TCP_PORT), timeout=5) as s:
    s.sendall((json.dumps(payload) + "\n").encode("utf-8"))
    response = s.recv(1024).decode("utf-8").strip()
    print("服务端应答:", response)
```

### Netcat 命令行测试
```bash
echo '{"carrierId":1,"wheels":[{"wheelId":1,"minValue":10.2,"maxValue":10.5,"baseValue":10.0,"deviation":0.5,"result":"OK","imageName":"sample.png"}]}' | nc -N 127.0.0.1 9000
```

---

## 构建与运行

```bash
# 编译
cmake -B build/Debug -DCMAKE_BUILD_TYPE=Debug -G Ninja
cmake --build build/Debug -j8

# 运行测试
ctest --test-dir build/Debug --output-on-failure

# 启动系统
./build/Debug/bin/CarrierVision
```

发布版打包（安装时自动收集 Qt 运行库、插件与 QML 模块，生成可直接拷贝运行的目录）：

```bash
cmake -B build/Release -DCMAKE_BUILD_TYPE=Release -G Ninja
cmake --build build/Release -j8
cmake --install build/Release      # 输出到 install/CarrierVision_linux_<版本>
```

也可以用 `scripts/` 下的一键脚本（Windows 用 `.cmd`，Linux 用 `.sh`）：

```bash
scripts/build.sh [Debug|Release] [--no-test] [--clean]   # 配置、编译 -j8、运行 ctest
scripts/install.sh [目录] [--build-dir <构建目录>]        # 对已编译的 build/Release 安装部署（不编译）
```

先用 build 编译再用 install 打包；install 会检查构建目录是否最新（源码或 git 提交有变化时拒绝安装），避免打出旧版本。版本号随 git 提交自动更新，无需删除构建目录。

Windows 下 `scripts\build.cmd` 自动加载 MSVC 环境（vswhere）并选用 `C:\Qt` 下版本最高的 `msvc*_64` 套件，可用环境变量 `QT_DIR` 指定。Windows 的安装部署由 `cmake/DeployWindows.cmake` 完成（调用 windeployqt），不需要 Python；Linux 的安装部署仍使用 `scripts/deploy_linux.py`，需要 python3。

持续集成：推送到 `main` 或向 `main` 发起 PR 时，GitHub Actions 自动执行 Windows 构建、全部测试并生成两个 zip（在运行记录的 Artifacts 中下载，保留 14 天）：完整包 `CarrierVision_windows_<版本>` 含 Qt 运行库与 `assets/`，用于首次部署或 Qt 版本、字体、模型变化时；增量包 `..._update` 只含程序本体与启动脚本，现场已装过完整包时解压覆盖即可升级。也可在 Actions 页面手动对任意分支运行。

---

## 运行配置与运维

### 1. 可调配置（`data/dataAgc.db` 的 `system_config` 表）

界面未提供入口的配置可直接修改该表（`key`、`value`），重启后生效：

| key | 默认值 | 说明 |
| :--- | :--- | :--- |
| `log/level` | 发布版 `info`，调试版 `debug` | 日志级别：`trace` / `debug` / `info` / `warn` / `error` |
| `network/allowList` | 空（不限制） | FTP 与 TCP 的来源 IP 白名单，逗号分隔，支持 CIDR，如 `192.168.1.0/24,10.0.0.5` |
| `ftp/passivePortMin`、`ftp/passivePortMax` | `50000`、`50100` | FTP 被动模式端口范围 |
| `storage/warnPercent` | `10` | 剩余空间低于该百分比时告警 |
| `storage/rejectUploadsPercent` | `5` | 低于该百分比时 FTP 拒收新上传，并触发紧急清理 |
| `storage/rejectDataPercent` | `2` | 低于该百分比时 TCP 也停止入库 |

### 2. 数据保留与清理
- 每天在设定时刻清理超过保留天数的检测记录与图片；程序关闭期间错过的清理会在启动后补做；
- 没有任何记录引用的图片，超过保留期 7 天后删除；
- 存储空间不足时执行紧急清理：从最旧的数据开始，逐步缩短保留期，直到恢复到告警阈值以上，最少保留最近 7 天。

### 3. 数据库备份与恢复
- 每天在清理时刻在 `data/backup/` 下备份（`VACUUM INTO`，会完整读一遍库），保留最近 3 份；整库完整性检查（`quick_check`）每周一次，备份失败时当天补做；日志记录清理、检查和备份各自的用时；
- 数据查询页的总数和统计页的各项计数，在按整天选择日期、不按图片名搜索时读按日汇总表（每天每架每轮每种结果一行），不再逐条计数；升级后首次启动由维护线程在后台逐天补全旧数据，补全前按原方式计数；
- 维护完成后和每 30 分钟，后台对最近 7 天执行一次数据查询页默认条件的计数（只为把索引页留在系统缓存中，避免当天第一次查询在机械盘上很慢），日志记录用时，超过 10 秒时告警数据库所在磁盘过慢；
- 程序异常退出后再次启动，或日常检查发现损坏时，启动前会自动检查数据库；损坏时把原库改名为 `dataAgc.db.corrupt-时间` 保留，并从最近一份可用备份恢复（备份之后写入的数据会丢失）。

### 4. 故障诊断与自动重启
- 运行日志统一写入 `logs/carrier_YYYY-MM-DD.log`（含 FTP、TCP 与入库日志，可在「日志查询」页按日期范围检索，单次最多 92 天）。INFO 保留服务启停、连接、每批 TCP 入库及已关联/待图片轮数；FTP 图片每分钟汇总接收张数、回填记录轮数、进入缓存张数和当前待关联缓存量，无图片时不输出，正常退出时补记不足一分钟的汇总。两种关联顺序均可核对：图先到由 TCP 入库日志统计，记录先到由 FTP 汇总统计（各汇总窗口独立，不保证同一分钟对齐）。逐条 FTP 命令、应答、目录确认、图片归档/关联明细和 TCP 接收明细为 DEBUG 级别，排查具体文件时将 `log/level` 设为 `debug` 并重启；告警和错误仍逐条记录，QML 警告统一经 Qt 消息处理器记录一次；
- 旧版本在程序目录单独写的 `ftp.log`、`ftp.log.1`，升级后首次启动时移入 `logs/ftp_legacy_时间.log`，按日志保留天数清理；
- 程序崩溃时，Linux 在 `logs/crash.log` 记录调用栈，Windows 在 `logs/` 下生成 `crash_时间.dmp`；
- FTP / TCP 服务因端口占用等原因启动失败后，每 30 秒自动重试；
- 自动重启：Linux 使用发布包中的 `carriervision.service`（systemd 用户服务，文件内有安装说明）；Windows 使用 `CarrierVision_watchdog.bat` 启动，异常退出后 5 秒自动重启。

### 5. 联调与长时间运行测试
`scripts/simulator.py` 按节拍模拟 12 路相机的 FTP 上传与 TCP 报文，可注入异常数据并采样进程资源：

```bash
python3 scripts/simulator.py --interval 5 --duration 72h --fault-rate 0.05 --pid $(pgrep -x CarrierVision)
```

默认使用 `agc` / `123456` 账户和 21、9000 端口，现场修改过时用 `--user`、`--password`、`--ftp-port`、`--tcp-port` 指定。出现非预期结果（正常数据被拒、异常数据被接受、被测进程退出）时退出码为 1。

---

## 报警统计与人工处置

报警统计默认查询含今天在内的近 7 天，重置恢复此范围，统一显示全部轮位（1～16），不再按驱动轮、走行轮筛选。左侧架号列表显示未处理频次和已处理频次，处置成功后重新查询并刷新计数，保留当前架号、轮位和原图选择。未处理仅统计尚未处置的 NG 记录，已处理仅统计已换轮记录，误报单独计数。轮位行显示 NG 总数、待处置、已处理及误报数量，并提供「已处理」「误报」操作；已处理表示现场已经换轮。

操作仅覆盖当前已查询日期范围内、相同架号和原始轮号的未处置 NG 记录。`record.is_handled` 和 `record.is_false_alarm` 为独立于检测结果的人工处置字段（默认 0），两种处置互斥且已处置记录不可重复修改。新收到的记录默认未处置。升级时自动为现有数据库加列，无需删库。人工处置不修改客户端的 `result`、测量值、图片或原有 NG 统计，也不更改最新检测报警缓存。

右侧异常原图按时间倒序逐张浏览，支持上一幅、下一幅及点击放大；同一落盘图片不区分大小写去重，同名的不同落盘版本分别展示。已处置记录仍可查看，图片尚未到达或文件缺失时显示提示。图像分页没有 200 条上限。

确认「已处理」或「误报」时须填写处置人员：可从“系统设置 → 报警处置”预设的名单中下拉选择，也可直接输入名单外的姓名（最长 32 字符，空白自动折叠）；为空时提示“请填写处置人员”并不提交。上次使用的姓名自动带出。每次处置都以“报警处置完成，操作员=…，架号=…，轮位=…，操作=…，日期=… 至 …，更新记录=…”写入日志。

确认「已处理」时，对话框还列出同一架号的驱动轮 1～8 和走行轮 1～8 勾选框（本次处置的轮位已选中且不可改）：人工换轮时如发现软件未检出的其他破损轮，在此勾选，每个勾选的轮位以“报警处置未检出登记，操作员=…，架号=…，轮位=…，操作=未检出（人为更换，软件未检出）…”写入报警处置日志。

每次处置成功后，在当前 Windows 用户桌面的 `CarrierVision_报警处理记录.csv`（UTF-8 带 BOM）追加记录：文件不存在时先写表头，之后只追加、不覆盖。列为：时间、CARRIER ID（架号）、驱动轮1～8、走行轮1～8、操作、处理人、备注。每个轮位事件一行，在对应轮位列打标记：`×` 已处理、`☆` 误报、`○` 未检出（人为更换轮，软件未检出），操作列分别为“已处理 / 误报 / 未检出”。例如点「已处理」并勾选 2 个未检出轮，追加 3 行。CSV 不保存颜色，只用符号区分。文件正被 Excel 打开而无法写入时，处置状态照常入库，界面弹出提示，本次 CSV 行不补写（可在日志的报警处置记录中查到）。

日志查询选择“日志类型 = 报警处置”时可「导出」为 Excel（.xlsx）或 CSV（UTF-8 带 BOM，Excel 可直接打开）。导出内容为当前日期范围、级别、关键字下的**全部**处置记录（不只是当前页），按时间正序，列为：时间、级别、事件、操作员、架号、轮位、操作、日期范围、更新记录、内容（日志原文）。导出在后台线程执行，完成后可直接打开所在文件夹。CSV 中以 `=`、`+`、`@` 等开头的文本会加 `'` 前缀，防止被 Excel 当作公式。

---

## 统计导出与周报编号

本次轮位展示升级后，新生成的轮级 CSV 增加 `position_no`、`wheel_type`、`type_index` 身份列：

- `wheel_id`：协议/数据库轮号，即轮位，含义不变。
- `position_no`：界面显示轮位1～16，与 `wheel_id` 相同，保留此列便于按表头识别格式。
- `wheel_type`：`drive` 为驱动轮，`walk` 为走行轮。
- `type_index`：本轮系内序号1～8。

轮位统计及日期栏兜底导出表头为 `wheel_id,position_no,wheel_type,type_index,ok数,ng数`；周报表头为 `carrier_id,wheel_id,position_no,wheel_type,type_index,ok_count,ng_count,total,loss_rate`。`loss_rate` 仍为0～1的比例。驱动/走行周报的物理分组与原有文件命名不变。

架号统计和报警统计导出的是整组汇总，不具备单轮身份，新增 `wheel_type,position_range` 说明轮系和轮位范围，不填造单轮编号。报警统计导出使用 `wheel_type=all`、`position_range=1～16`，并增加未处理频次、已处理频次列。旧版轮级导出中“轮号”与周报 `wheel_id` 都是轮位；历史已生成文件不改写，已经登记的周报不重复生成。读取 CSV 时应按表头识别格式，固定列号的外部程序需要适配新增列。

---

## 目录结构

```text
CarrierVision/
├── CMakeLists.txt
├── cmake/               版本号计算（version.cmake），生成 version.h 到构建目录；Windows 安装部署（DeployWindows.cmake）
├── src/
│   ├── main.cpp         程序入口、单实例保护、数据库完整性检查与初始化
│   ├── app/             AppController（QML 门面）、图像列表模型、批次类型
│   ├── network/         内置 FTP 服务（独立线程）、TCP 数据接收、来源 IP 白名单与登录封禁
│   ├── ingest/          图像校验提交、TCP 批次解析入库、FTP/TCP 关联
│   ├── data/            表结构、统计/搜索查询、持久化配置、归档清理、周报、数据库备份与恢复
│   └── common/          通用工具、日志、磁盘空间监控、崩溃记录、version.h.in
├── qml/                 界面（按功能页分子目录，common/ 为公共组件）
├── assets/
│   ├── icons/           SVG 图标与程序图标，编译进程序资源
│   └── models/          首页 3D 装配体模型
├── packaging/           随安装包分发的文件
│   ├── README.txt       发布说明
│   ├── linux/           启动脚本、桌面快捷方式、systemd 守护服务
│   └── windows/         exe 图标资源、环境变量注册脚本、守护启动脚本
├── scripts/             一键构建与安装脚本（build / install，.sh 与 .cmd）、Linux 依赖部署脚本、产线模拟器 simulator.py
├── tests/               QtTest 单元测试与集成测试
├── third_party/         仅头文件的第三方库（版本见其中 README.md）
├── docs/                发布记录、两轮优化方案及实测数据
└── .github/workflows/   Windows 构建、测试与打包
```

源码以 `src/` 为头文件根目录，包含时写子目录路径，例如 `#include "data/DbSchema.h"`。
