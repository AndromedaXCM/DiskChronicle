# DiskChronicle

Windows 物理硬盘健康检测与历史记录对比工具。基于 C++17、Win32、DirectX 11、Dear ImGui、ImPlot 和 SQLite 编写，单可执行文件运行，历史快照保存在程序同目录 `cache\history.db`，不写注册表，不依赖外部运行时。

## 功能说明

- 读取本机 NVMe SSD、SATA SSD、SATA 机械硬盘，以及常见 USB 移动硬盘盒的 SMART / NVMe 健康数据。
- 扫描结果写入同目录 `cache\history.db`，按规范化型号与硬件序列号区分硬盘，更换接口或接入多块同型号硬盘时各自独立记录；移动硬盘拔除后仍可查看已保存的历史记录。
- 支持任选两条历史快照计算差值（Δ）与日均变化量，内置“今天 vs 昨天”“最新 vs 上一检测日”“最新 vs 上一次”“最早 vs 最新”快捷切换，并提供单指标历史趋势折线图。
- 支持无界面命令行采集（`--snapshot`）、文本报告（`--cli`）和 JSON 输出（`--json`），可配合 Windows 任务计划程序定时记录。

## 使用限制

- 权限要求：原生 NVMe 一般在普通用户权限下即可读取；SATA 与 USB 桥接设备的 SCSI/ATA 透传需要管理员权限。未提权时仍可打开界面查看已有历史记录，工具栏可手动以管理员身份重启。
- 控制器透传限制：部分不支持透传的 USB 桥接芯片或硬件 RAID 卡会拦截 SMART 指令，此类设备在界面中显示为“读取受限”及具体原因，不写入历史快照。
- 目录写权限：程序默认在自身所在目录创建 `cache\history.db`。若放置在 `C:\Program Files` 等受限目录且未提权，缓存将无法写入；建议放在普通可写目录，或通过 `--db` 参数指定数据库路径。

## 使用方法

### 图形界面

直接运行 `DiskChronicle.exe`，启动后默认扫描一次本机磁盘并保存有效快照：

- 当前快照与全部计数：显示型号、序列号、固件、容量、盘符、读取通道、核心指标卡片及完整指标表（ATA 硬盘可展开查看原始 SMART 属性表）。
- 历史对比与折线图：积累至少 2 条快照后可对比任意两次记录的变化量和日均变化。折线图标记对比基线 A 与目标 B，支持“仅显示 A~B 区间”和收起下方对比明细；时间轴最大缩放跨度限制为 1 年，跨年记录按年拖动查看。
- 历史缓存管理：查看数据库路径与大小，支持手动指定基线 A / 目标 B、删除单条快照或清空指定磁盘的全部历史记录。

### 命令行与计划任务

配置每日定时采集可在 Windows 任务计划程序中执行：

```cmd
DiskChronicle.exe --snapshot
```

命令行参数：

| 参数 | 说明 |
|---|---|
| （无参数） | 启动图形界面，尝试 UAC 提权，自动扫描并将有效快照写入缓存 |
| `--no-elevate` | 不触发 UAC 提权弹窗，以当前权限直接运行 |
| `--no-auto-save` | 启动图形界面，本次扫描不自动写入缓存 |
| `--snapshot` | 无界面扫描并将有效快照写入 `cache\history.db`（写库失败返回退出码 `2`，无可读磁盘返回退出码 `3`） |
| `--json` | 无界面扫描并以 UTF-8 JSON 输出到标准输出（不写缓存） |
| `--cli` | 无界面扫描并输出纯文本报告（不写缓存） |
| `--export-log` | 在程序同目录导出 `DiskChronicle_YYYYMMDD_HHMMSS.log` 与 `DiskChronicle.log` |
| `--db <路径>` | 指定 SQLite 缓存数据库路径 |
| `--tab <0\|1\|2>` | 启动界面时打开指定标签页（0=当前快照，1=历史对比，2=缓存管理） |
| `--help` / `-h` | 输出命令行参数说明 |

注：程序使用 Windows GUI 子系统编译以避免定时运行弹出控制台黑框。任务计划程序会自动等待进程退出；在终端或脚本中同步调用时，PowerShell 可使用管道（如 `.\DiskChronicle.exe --json | ConvertFrom-Json`）或 `Start-Process -Wait -PassThru`，CMD 可使用 `start /wait DiskChronicle.exe --snapshot`。

## 采集指标与判定逻辑

设备未上报的属性显示为“不支持”，数据库中存为 `NULL`。

### 通用指标

- 温度：NVMe 取复合温度（`K - 273`）；ATA 取 `C2` 低字节当前温度（高字节通常存放历史极值或标志位），无 `C2` 时回退 `BE`。
- 通电时间：NVMe `0C`；ATA `09`（取低 32 位，兼容高字节带状态标志的固件）。
- 通电次数：NVMe `0B`；ATA `0C`。
- 不安全关机次数：NVMe `0D`；机械硬盘 `C0`；SATA SSD `C0`（无 `C0` 时取 `AE`）。单次扫描仅记录数值，历史对比出现新增（Δ > 0）时提示。
- 严重警告与阈值检查：
  - NVMe：解析 `01` 字段 Bit0~Bit5（备用空间不足、过温、可靠性下降、只读模式、易失内存备份失败、持久内存错误），非零判为异常。
  - SATA / 机械硬盘：执行 `SMART RETURN STATUS (0xDA)` 与 `SMART READ THRESHOLDS (0xD1)`，任一 Pre-Fail 属性 `当前值 <= 阈值` 或 `0xDA` 返回超限时判为异常。

### 分介质扩展指标

- NVMe SSD：可用备用空间与阈值（`03`/`04`）、寿命消耗比例（`05`）、累计读写量（`06`/`07`，同时换算 TB 与 TiB）、控制器忙碌时间（`0A`）、介质与数据完整性错误（`0E`，`> 0` 判为异常）、错误日志条目数（`0F`）、过温警告与严重过温累计时长（`10`/`11`）、温控降频计数（`12`）。其中 `0F` 在系统或工具发送不支持的探测命令时也会增加，单次数值不作为故障依据，仅跟踪历史增量。
- 机械硬盘（HDD）：主轴启停次数（`04`）、重映射扇区（`05`）、起转重试（`0A`）、报告的不可纠正错误（`BB`，同时检查原始值与归一化值）、命令超时（`BC`，取低 16 位兼容希捷分段编码）、机械冲击（`BF`）、磁头加载/卸载循环（`C1`，达 30 万/60 万次时提示）、重映射事件（`C4`）、待映射扇区（`C5`）、无法修复扇区（`C6`）、接口 CRC 错误（`C7`）。希捷等盘的 `01`、`07`、`C3` 原始值为多位复合编码，不按原始值大小报警；`C7` 静态非零标为“注意”，历史对比出现增长（Δ > 0）时判为异常。
- SATA SSD：寿命与磨损相关属性（`CA`/`E7`/`A9`/`E8`/`B1`/`AD`，自动跳过将 `E7` 用作温度的固件）、编程与擦除失败计数（`AB`/`AC`）、主机与闪存累计读写原始值（`F1`/`F2`/`E9`/`F5`/`F9`，各厂商单位不同，保留原始值用于同盘历史对比）。

## 支持协议

| 接口 / 设备类型 | 读取实现 |
|---|---|
| 原生 NVMe | `IOCTL_STORAGE_QUERY_PROPERTY`（Identify Controller / Namespace + SMART Log `0x02`） |
| USB-NVMe（Realtek RTL9210 等） | 按 USB VID `0x0BDA` 匹配，SCSI `0xE4` 透传 |
| USB-NVMe（JMicron JMS583 等） | 按 USB VID `0x152D` 匹配，SCSI `0xA1` 两阶段命令 + 跨进程命名互斥锁 |
| USB-NVMe（ASMedia ASM2362 等） | 按 USB VID `0x174C` 匹配，SCSI `0xE6` 透传 |
| SATA / USB-SATA（HDD、SATA SSD） | SAT-12 / SAT-16、按 VID 匹配的 JMicron `0xDF` 与 Sunplus `0xF8`、ATA Pass-Through、`SMART_RCV_DRIVE_DATA`、WMI 兜底 |

## 字体说明（MiSans）

桌面界面优先加载小米 MiSans 字体（`MiSans-Regular`）。MiSans 受小米《MiSans 字体知识产权许可协议》（https://hyperos.mi.com/font）约束，不适用 MIT 协议。本项目按该协议要求处理：
- 在软件“关于与许可”窗口中注明使用小米 MiSans 字体及版权归属；
- 直接加载官方原始 `MiSans-Regular.ttf`，不修改字形或二次开发；
- 源码仓库 `.gitignore` 已排除 `fonts/*.ttf`，不分发字体原文件。

运行期字体加载顺序：
1. 程序同目录 `fonts\MiSans-Regular.ttf`（或 `MiSans-Normal.ttf`、`MiSans-Medium.ttf`）
2. 编译时通过 `build.bat --embed-misans` 嵌入的 `MiSans-Regular.ttf` 资源（默认构建不嵌入字体二进制）
3. 系统或当前用户字体目录已安装的 `MiSans-Regular.ttf`
4. 回退至系统微软雅黑（`msyh.ttc`）或黑体（`simhei.ttf`），并在“关于与许可”窗口显示实际加载的字体

## 目录结构与编译

```text
src/
  disk_types.h         # 磁盘快照、指标、对比差值数据结构
  disk_analyzer.h/cpp  # NVMe / ATA SMART 与 IDENTIFY 校验解析
  disk_scanner.h/cpp   # 设备枚举、Win32 IOCTL、USB-NVMe/SATA 透传与 WMI 读取
  history_store.h/cpp  # SQLite 本地存储、表结构升级、快照对比与时间序列查询
  gui_app.h/cpp        # Win32 + DX11 + Dear ImGui + ImPlot 桌面界面
  main.cpp             # GUI / CLI 入口、退出码与 UAC 参数转发
tests/
  test_core.cpp        # 报文校验、SMART 解析与 SQLite 历史对比单元测试
third_party/
  imgui/               # Dear ImGui v1.91.9b (MIT)
  implot/              # ImPlot v1.1 (MIT)
build.bat              # 编译与单元测试脚本
```

编译环境：MSYS2 MinGW-w64 (UCRT64)，需安装 `g++`、`windres` 与静态库 `mingw-w64-ucrt-x86_64-sqlite3`。

```cmd
:: 默认构建（不内嵌字体文件）
build.bat --nopause

:: 可选：将本机或 fonts\ 目录下的官方 MiSans-Regular.ttf 嵌入单文件 exe
build.bat --embed-misans --nopause

:: 编译并运行单元测试
build.bat test --nopause
```

## 许可协议

- 本项目源代码采用 [MIT License](LICENSE)。
- 存储设备透传指令参考了 [CrystalDiskInfo](https://github.com/hiyohiyo/CrystalDiskInfo)（MIT License）。
- 界面与图表使用 [Dear ImGui](https://github.com/ocornut/imgui)（MIT）与 [ImPlot](https://github.com/epezent/implot)（MIT）；数据库使用 SQLite（Public Domain）。
- MiSans 字体版权归小米科技有限责任公司所有，适用《MiSans 字体知识产权许可协议》。
