# GTMT 地质样品运输监控终端

FS6818（ARM Cortex-A9 / 嵌入式 Linux）上的样品运输监控终端。本工程由已验证的原型工程
`geosample-terminal` 完整迁移而来：业务逻辑、协议字节、命令行为、数据文件格式均与原实现
一致，同时按 GTMT 框架完成了分层拆分、命名规范化、异常处理补全与逐函数中文注释。

## 目录结构

```text
GTMT/
├── main.c                  # 主程序：共享状态定义、模块生命周期编排、参数解析
├── include/                # 业务层头文件（契约）
│   ├── common.h            # SysStatus 共享状态、周期/标志位宏、状态锁、退出控制
│   ├── config.h            # 运行配置 g_cfg、config.ini 装载
│   ├── util.h              # 日志/时间/温度/字符串/文件/CSV/hex/地理距离
│   ├── proto.h             # 协议 V2.1 编解码接口
│   ├── store.h             # 本地持久化接口（记录/事件/离线队列/导出）
│   ├── sensor.h            # 业务层：采集与判定
│   ├── fan_ctrl.h          # 业务层：风扇温控
│   ├── alarm.h             # 业务层：蜂鸣报警
│   ├── indicator.h         # 业务层：三色状态指示灯
│   ├── led_key.h           # 业务层：按键 + 数码管显示
│   ├── upload.h            # 业务层：平台通信与历史轨迹补传
│   ├── command.h           # 业务层：命令行
│   ├── board_conf.h        # 板级设备节点、I2C 地址、驱动特性开关
│   └── driver/             # 驱动层头文件
│       ├── drv_temp.h  drv_door.h   drv_gps.h
│       ├── drv_fan.h   drv_buzzer.h drv_led_rgb.h
│       └── drv_led_num.h drv_key.h  drv_net.h
├── src/                    # 业务层实现
│   ├── config.c  util.c  proto.c  store.c
│   ├── sensor.c  fan_ctrl.c  alarm.c  indicator.c
│   └── led_key.c  upload.c  command.c
├── driver/                 # 驱动层实现
│   ├── drv_temp.c  drv_door.c  drv_gps.c
│   ├── drv_fan.c   drv_buzzer.c  drv_led_rgb.c
│   └── drv_led_num.c  drv_key.c  drv_net.c
├── drivers/light_electric_driver.c   # 箱门光电开关内核 misc 驱动（需单独 insmod）
├── docs/                   # 课程文档：命令速查、按键与数码管、运行状态指示灯
├── Makefile
└── README.md
```

## 分层与依赖规则

| 层 | 位置 | 允许依赖 |
|---|---|---|
| 应用编排 | `main.c` | 全部业务头 |
| 业务层 | `include/*.h` + `src/*.c` | `common.h`、`util.h`、`config.h`、`store.h`、`proto.h`、`driver/drv_*.h` |
| 驱动层 | `include/driver/*.h` + `driver/*.c` | 自己的头、`board_conf.h`、`util.h`、系统头 |
| 板级配置 | `include/board_conf.h` | 无（纯宏） |

硬性约束（迁移时逐条落实）：

- 业务层**不得**直接访问 `/dev` 节点、不得调用 `ioctl`/`socket`，硬件一律经过 `drv_*.h`。
- 驱动层**不得**包含任何业务头（`common.h`/`store.h`/`sensor.h` …），也不反向引用业务函数。
- 依赖方向单向：`main → 业务 → 驱动 → 板级配置`，无环。
- 原实现中 `net.c` 直接 `#include "hal.h"` 的反向依赖已消除：网络层只依赖 `proto.h` 与
  `driver/drv_net.h`。

## 返回值约定

| 函数类别 | 约定 |
|---|---|
| `*_init` / 读取类（`drv_temp_read`、`drv_gps_read`、`store_settings_load` 等） | `0` 成功，`-1` 失败 |
| 纯设置类（`drv_fan_set`、`drv_led_rgb_set`、`indicator_set_mode` 之外的输出函数） | `void` |
| 布尔型查询（`file_exists`、`app_is_running`） | `1` 真 / `0` 假 |

说明：原工程统一是"1 成功 / 0 失败"，迁移时全部按上表改写；单路硬件缺失不会让程序退出，
驱动返回 `-1`、业务侧打印告警后降级继续运行（与原 `hal_init()` 的容错行为一致）。

## 线程模型

`main()` 依次初始化模块，再为需要并发的模块创建线程，主线程进入命令行：

| 线程 | 周期 | 职责 |
|---|---|---|
| `sensor` | 200ms | 读温度/箱门/GPS，算派生状态与标志位，写边沿事件、运输记录、`status.json` |
| `fan_ctrl` | 200ms | 温度越界或平台遥控时驱动继电器 |
| `alarm` | 200ms | 温度越界 / 平台开门报警 / 作业状态触发蜂鸣器 |
| `indicator` | 10ms | 四套节拍（启动/正常/报警/无网无 GPS）驱动三色灯 |
| `led_key` | 20ms | 扫描按键、10 页数码管显示、10s 静默后自动轮播 |
| `upload` | 30ms | 连接/重连、收包分发、心跳、位置上报、离线补传、历史轨迹补传 |
| `command` | — | 主线程命令行，不占独立线程 |

退出流程：`command_loop()` 返回 → `app_request_exit()` 置 `g_app_running=0` → `join_workers()`
等待全部线程退出 → 按初始化逆序 `deinit_modules()`（先停命令/网络，最后熄灭指示灯、恢复内核
printk）→ `store_deinit()`。所有线程均为 joinable，不再使用 detached 线程。

驱动内部线程：`drv_door.c`（光电开关 `read()` 阻塞，需常驻读取）与 `drv_buzzer.c`（轻音脉冲）
各有一个私有线程，`*_deinit()` 中先 `pthread_join` 再 `close(fd)`。

## 共享状态与加锁

全部运行状态集中在 `SysStatus g_sys_status`（定义在 `main.c`，声明在 `common.h`），
读改写必须成对使用 `GTMT_STATUS_LOCK()`/`GTMT_STATUS_UNLOCK()`，需要整体一致时用
`status_snapshot()` 取快照。约定：

- 锁内只做内存读写，**不**打印日志、不调用 `store_*`、不操作硬件（与原实现一致）。
- `store.c` 内部只有自己的 `g_store_lock`，从不访问 `g_sys_status`，两把锁不嵌套。
- 写权限按模块划分：`sensor` 写采样值与派生量，`fan_ctrl` 写 `fan_on`，`alarm` 写 `buzzer_on`，
  `upload` 写 `net_ok`/统计与平台下发的 `fan_remote`/`remote_door_alarm`/`work_status`/阈值。

## 构建

需要 GCC、GNU Make 与 pthread（`clock_gettime` 在旧工具链上位于 librt，Makefile 已链接）。

```sh
make                 # 本地编译，产物 ./gtmt
make clean
```

交叉编译（ARM 开发板）：

```sh
make clean
make CROSS_COMPILE=arm-linux-
```

只做语法检查（不链接，便于在无硬件的主机或 CI 上跑）：

```sh
make syntax
```

源文件由 `$(wildcard src/*.c)`、`$(wildcard driver/*.c)` 自动收集，新增模块不需要改 Makefile。

## 运行

```sh
./gtmt                                  # 使用 ./data 作为数据目录
./gtmt --data-dir /mnt/udisk/gtmt-data  # 指定数据目录
./gtmt --host 192.168.1.10 --port 9000  # 覆盖平台地址（优先于 config.ini）
./gtmt --selftest                       # 只做协议自检（18 项），不初始化硬件
./gtmt --help
```

启动后主线程进入命令行，支持：

| 命令 | 说明 |
|---|---|
| `help` / `?` | 完整帮助 |
| `info` | 温度/阈值/箱门/风扇/蜂鸣器/报警位/定位/网络/收发统计/历史轨迹 |
| `records [条数] [--from] [--to]` | 运输记录查询 |
| `events [条数] [--from] [--to]` | 事件日志查询 |
| `export <records\|events\|all> [路径]` | 导出 CSV（UTF-8 带 BOM，Excel 可直接打开） |
| `uppath <路径文件>` | 历史轨迹逐点补传（必须指定文件；完整路径或数据目录下的文件名） |
| `quit` / `exit` | 退出 |

## 数据文件

全部位于数据目录（默认 `./data`）：

| 文件 | 说明 |
|---|---|
| `config.ini` | 运行配置，不存在时自动生成带注释的默认文件 |
| `settings.txt` | 平台下发的阈值/电话，优先级高于 `config.ini` |
| `records.csv`（18 列）/ `events.csv`（5 列） | 运输记录与事件日志 |
| `offline_frames.txt` | 离线上行帧缓存（十六进制文本行，上限 `offline_max`） |
| `status.json` | 运行态快照，1 秒刷新一次，供上位机轮询 |
| `exports/` | 导出目录 |

CSV 写入策略为"先写 `<文件>.tmp` 再 `rename` 原子替换"，日志与控制台输出使用 UTF-8。

## 硬件与设备节点

| 功能 | 节点/地址 | 驱动来源 |
|---|---|---|
| 温度（LM75，9 位模式） | `/dev/i2c-2`，地址 `0x4f` | 内核 i2c-dev |
| 箱门光电开关 | `/dev/light_E` | `drivers/light_electric_driver.c`（需 `insmod`） |
| 风扇（继电器） | `/dev/relay` | 板载 relay 驱动 |
| 蜂鸣器 | `/dev/beep` | 板载 beep 驱动（默认轻音脉冲） |
| 三色灯 | `/dev/led` | 板载 fs6818_led 驱动 |
| 按键 | `/dev/input/eventN`（按 `i2cKEY` 自动识别） | zlg72128 驱动 |
| 数码管 | `/dev/i2c-2`，地址 `0x30` | zlg72128 驱动（I2C 直写 DpRam） |
| GPS | `/dev/ttyUSB1`（NMEA）/ `/dev/ttyUSB2`（AT） | EC20 模块 |

注意：

- 三色灯驱动内部把 GREEN/BLUE 的引脚注释写反了，物理红=`'r'`、物理绿=`'b'`、物理蓝=`'g'`，
  映射已在 `driver/drv_led_rgb.c` 内修正。
- 运行期会压低 `/proc/sys/kernel/printk` 以抑制 LED/蜂鸣器驱动的刷屏输出，退出时恢复；
  若进程被 `kill -9`，需要重启或手工恢复该值。
- 箱门驱动为中断模式，`read()` 阻塞，因此必须常驻线程读取（`drv_door.c` 已封装）。

## 从 geosample-terminal 迁移的对应关系

| 原文件 | 现位置 |
|---|---|
| `main.c`（命令部分） | `src/command.c`（`main.c` 只保留生命周期编排） |
| `app.h/app.c` | `include/common.h` + `include/config.h` + `src/config.c` + `main.c`（状态定义） |
| `monitor.c` | `src/sensor.c`（采集/判定/记录）+ `src/fan_ctrl.c` + `src/alarm.c` |
| `led.c` | `src/indicator.c` |
| `ui.c` | `src/led_key.c` |
| `net.c` | `src/upload.c`（下行指令拆成每指令一个函数） |
| `proto.c` / `util.c` / `store.c` | `src/proto.c` / `src/util.c` / `src/store.c` |
| `hal_board.c` + `os_posix.c` | `driver/drv_*.c`（9 个驱动）+ `src/util.c`（时间） |
| `hal_sim.c` / `os_win32.c` / `build_win.bat` / `tools/platform_sim.py` | 已移除（不再提供 PC 仿真后端） |

## 验证情况

已在主机侧完成：

1. `--selftest` 协议自检 18 项全部通过（含帧结构、转义、经纬度、BCD 时间、阈值应答）；
   自检期间临时使用示例 BCD 并在返回前恢复，不受现场手机号/终端 ID 配置影响。
2. 全量语法检查（21 个编译单元，`-Wall -Wextra`）零错误；Linux 专有头文件在主机上以临时垫片替代。
3. 核心功能测试全部通过：配置装载与 settings 覆盖、记录/事件追加、
   两类导出、`status.json`（含 `local_door_alarm`）、离线队列先进先出（`offline_frames.txt`）、
   温度/CSV/十六进制/距离工具函数。
4. 命令行测试全部通过：`help/info/th/records/events/export/uppath/quit`、
   非法参数与未知命令处理、`th` 本地阈值保存并立即生效。
5. 运行期功能验证：离线队列累计、`uppath` 参数校验、`quit` 正常退出。

本次迁移同时补齐/修正：

- 本机门开超时报警（`local_door_alarm`）：门持续开启超过 `door_hint_sec` 秒触发蜂鸣器，
  关门解除，参与 `alarm_active`、报警位、事件与 `status.json`。
- 真实平台 0x8811 帧的兼容解析（`lenient_parse_8811`）。
- 离线队列文件名恢复为 `offline_frames.txt`，与旧版本数据兼容。
- 开机时间兜底校准（文件 mtime）与平台 HTTP Date 联网对时（`NO_NET_TIMESYNC=1` 可跳过）。
- 恢复本地 `th` 温度阈值命令（原实现已有，帮助文本同步）。

尚未完成（需要开发板）：

- ARM 交叉编译与板上运行（本机无 ARM 工具链，WSL 不可用）。
- 真实硬件回路：I2C 温度/数码管、光电开关、继电器、蜂鸣器、三色灯、按键、EC20 GPS、
  平台 TCP 联调。
