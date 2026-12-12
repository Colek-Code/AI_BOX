# AI BOX

> 📘 [D_Code 开发指南](apps/D_Code/README.md) · 📋 **[更新日志 (CHANGELOG)](CHANGELOG.md)** · 🛠️ [代码入口](#代码入口)

基于杰理 AC791N SDK 1.2.14 的触屏语音终端固件，使用 C 和 LVGL 开发。
应用源码位于 [apps/D_Code](apps/D_Code/README.md)，工程包含 SDK、预编译库和界面资源。

## 🆕 最新更新

| 日期 | 阶段里程碑 | 核心亮点 |
| --- | --- | --- |
| `2026-12-09 ～ 12-12` | 低延迟语音唤醒、会话恢复与无线参数优化 | 离线唤醒本地提示音、最长 3 s 有界预录、WT328C 射频校准、日志收敛 |
| `2026-11-25` | 开放 AI BOX 硬件原理图 | 公开 `AI BOX AC7916A V1.0` 硬件原理图 |
| `2026-11-23` | 四键 ADKEY 交互与本地音乐控制 | 四键对话/待机重配/切歌/连调音量、断点失效恢复 |

👉 查看完整功能演进、历史里程碑与升级注意事项：**[CHANGELOG.md](CHANGELOG.md)**

## 功能

- 分页桌面、下拉控制中心、设置和 0°／180° 屏幕翻转。
- Qwen 语音对话、字幕和小乐离线唤醒。
- TF 本地音乐列表、播放／暂停、切歌及音频交接。
- 日历、日程、本地闹钟和番茄钟。
- 相机预览、计算器和 HTTPS OTA。

## 服务开通

**使用 AI 对话前，请联系销售为应用开通 Qwen 会话 License，并确认接入模式和设备名。** 本版集成千问 RTOS C SDK v1.3.1，设备端无需填写百炼模型 API Key。

- **半托管（默认）**：按销售提供的出厂设备名和激活码接入，设备通过拓达服务器获取会话 Token，模型 Key 由服务端管理。
- **全托管**：请先由销售确认该 AppId 已在阿里服务端完成模型 Key 配置，并取得对应的 License 接入配置。设备使用唯一设备名首次注册，保存签发凭据；再次上电后复用凭据，从阿里获取新 Token 并建立对话。无需在控制台提前逐台激活。

已注册设备日常重刷请使用 `ac791n_D_Code_keep_vm` 保留本机凭据。若注册已发出但凭据尚未保存，请联系销售核对该设备的签发状态，避免清 VM 后重复注册。

使用 OTA 升级服务器也需联系销售开通。

**销售 Carl：13590172235（微信同号）**

## 默认硬件

| 项目 | 配置 |
| --- | --- |
| 芯片 | AC791N |
| Flash / SDRAM | 16 MB / 8 MB |
| 显示与触摸 | GC9307 / HYN，320 × 240 逻辑界面 |
| 本地存储 | TF 卡，FAT32 |
| 功放 MUTE | PB2，输出低电平，关闭 DAC 自动 MUTE |

板型和默认方向在 [board_config.h](apps/D_Code/config/board_config.h) 中选择。

## 获取源码

安装 Git 和 Git LFS 后执行：

```powershell
git lfs install
git clone https://github.com/Colek-Code/AI_BOX.git
cd AI_BOX
git lfs pull
```

SDK 归档和字体使用 Git LFS，编译前需下载实际文件。

## 编译与烧录

Windows 下安装匹配 SDK 的杰理 pi32v2/r3 工具链，默认目录为 `C:/JL/pi32/bin`。
用 VS Code 打开工程并运行构建任务，默认任务只编译和链接。

| 任务 | 行为 |
| --- | --- |
| `ac791n_D_Code_elf` | 编译、链接，生成 ELF |
| `ac791n_D_Code_keep_vm` | 编译并烧录，保留 VM |
| `ac791n_D_Code` | 编译并烧录，清除 VM |

在工程根目录使用 PowerShell 编译：

```powershell
.\.vscode\winmk.bat ac791n_D_Code_elf
```

工程附带 `YT-BOX.key`，烧录时须与目标芯片匹配。配置、出厂身份和 OTA 见 [D_Code 开发指南](apps/D_Code/README.md)。
芯片样品及下载支持入口：[样品渠道](https://item.taobao.com/item.htm?ft=t&id=1008161308862)。

## 代码入口

| 目录 | 内容 |
| --- | --- |
| `apps/D_Code/app` | 启动与服务装配 |
| `apps/D_Code/config` | 板型、功能、接入和运行配置 |
| `apps/D_Code/framework` | 页面、事件和 LVGL 公共机制 |
| `apps/D_Code/board`、`platform` | 板级和驱动适配 |
| `apps/D_Code/modules` | 应用、服务和集成模块 |
| `cpu`、`include_lib`、`lib` | SDK 与预编译依赖 |

模块说明：[Qwen](apps/D_Code/modules/integrations/qwen/README.md) · [本地音乐](apps/D_Code/modules/services/local_music/README.md) · [界面资源](apps/D_Code/modules/applications/product_ui/assets/README.md)。

项目许可证见 [LICENSE](LICENSE)。SDK、字体和第三方库沿用各自许可证；历法来源见 [NOTICE](apps/D_Code/modules/applications/product_ui/features/time/calendar_data/NOTICE.md)。
