# ESP32 16 路继电器 MCP 控制器

基于 ESP32 + Arduino 的 16 路继电器控制板，通过小智 AI 的 MCP 协议接入，可用语音控制每一路继电器；同时提供本地 Web 配网与手动控制页面。

> 本项目使用了第三方开源库 **xiaozhi-mcp**（作者 toddpan），它并非「小智」官方仓库。使用与分发请遵守其自身许可，详见文末「第三方组件与许可」。

## 功能特性

- 16 路继电器独立开/关控制
- 语音控制：向小智 MCP 服务注册工具，按板号区分多块设备
- Web 配网：AP 热点 + Captive Portal，支持附近 WiFi 扫描
- WiFi 断线自动重连；失败达到设定次数后自动进入配网模式兜底
- 长按 IO0 2 秒进入配网模式；长按 10 秒恢复出厂设置
- 16 路通道可自定义名称，保存于 LittleFS
- 单路状态查询、全部状态查询、全开、全关
- 板载 LED 指示 MCP 在线状态（在线常亮，离线/配网慢闪）

## 硬件要求

- 开发板：ESP32 Dev Module
- Flash 模式：QIO
- 分区表：`Default 4MB with spiffs`（需包含 SPIFFS/LittleFS 分区）
- Arduino-ESP32 核心：3.x（推荐 3.3.x）

### 引脚定义

| 通道 | GPIO | 通道 | GPIO |
| --- | --- | --- | --- |
| CH1 | 25 | CH9 | 4 |
| CH2 | 33 | CH10 | 16 |
| CH3 | 27 | CH11 | 18 |
| CH4 | 26 | CH12 | 19 |
| CH5 | 12 | CH13 | 23 |
| CH6 | 32 | CH14 | 2 |
| CH7 | 17 | CH15 | 21 |
| CH8 | 13 | CH16 | 22 |

| 其它 | GPIO |
| --- | --- |
| 板载 LED | 15 |
| 配网/清配按键 | 0 |

> 注意：CH14 使用 GPIO2（启动 strapping 引脚），上电瞬间不要被外部电路拉低，否则可能无法正常启动。

## 依赖库

1. **xiaozhi-mcp**（作者 toddpan）：<https://github.com/toddpan/xiaozhi-esp32-mcp>
   - 将仓库下载后，把 `xiaozhi-mcp` 目录放入 Arduino 的 `libraries` 目录，或用「Sketch → Include Library → Add .ZIP Library」导入。
2. **ArduinoJson**（作者 Benoit Blanchon）：在 Arduino 库管理器中搜索安装。
3. **ESP32 Arduino Core 3.x**（推荐 3.3.x）
4. xiaozhi-mcp 内部还依赖 **arduinoWebSockets** 的 `WebSocketsClient`（库管理器安装）。

## 快速开始

1. 用 Arduino IDE 打开 `esp32_16relay_mcp/esp32_16relay_mcp.ino`。
2. 开发板选择 `ESP32 Dev Module`，Flash 模式 `QIO`，分区表选择 `Default 4MB with spiffs`。
3. 安装上述依赖库后编译、烧录。
4. 首次上电（无配置）会自动进入配网模式：
   - 连接热点 `XiaoZhi-16Relay-XXXX`（XXXX 为 MAC 后四位）。
   - 浏览器访问 <http://192.168.4.1> 打开配网页面。
   - 填写：板子序号（01~10）、WiFi 名称与密码、MCP Token（小智平台分配，可粘贴完整 wss 链接）、连接失败重试次数（0~20）。
5. 保存后设备自动重启并连接 WiFi，通过 `wss://api.xiaozhi.me/mcp/?token=...` 接入 MCP 服务。

### 按键操作

| 操作 | 效果 |
| --- | --- |
| 长按 IO0 约 2 秒 | 进入 AP 配网模式 |
| 长按 IO0 约 10 秒 | 恢复出厂设置（清空 WiFi/Token/板号/通道名后重启） |

## 配置文件（LittleFS）

设备在 LittleFS 中保存两个文件；也可通过 Web 页面修改。

`/config.json`：

```json
{
  "boardId": "01",
  "ssid": "your-wifi-ssid",
  "pwd": "your-wifi-password",
  "token": "your-mcp-token",
  "wifiRetry": 3
}
```

`/names.json`（16 个通道名称，按顺序）：

```json
["第一路","第二路","第三路","第四路","第五路","第六路","第七路","第八路",
 "第九路","第十路","第十一路","第十二路","第十三路","第十四路","第十五路","第十六路"]
```

> `wifiRetry`：`0` 表示只重连 WiFi、永不自动进入 AP；`1~20` 表示失败 N 次后进入 AP 兜底。

## Web 页面

| 路径 | 功能 |
| --- | --- |
| `/` | 配网控制台（WiFi 扫描、参数保存） |
| `/control` | 16 通道手动控制 |
| `/rename` | 修改通道名称 |

## MCP 工具

工具名带板号后缀 `XX`（即配网页面填写的板子序号），便于多块设备共存：

| 工具 | 说明 |
| --- | --- |
| `road_ctrl_16_XX` | 控制通道，参数 `ch`(1~16)、`state`(`on`/`off`) |
| `road_get_status_16_XX` | 查询单路状态，参数 `ch`(1~16) |
| `road_get_all_status_16_XX` | 查询全部通道名称与状态 |
| `road_all_on_16_XX` | 全部打开 |
| `road_all_off_16_XX` | 全部关闭 |
| `open_ap_mode_XX` | 打开配网热点（等同长按 IO0） |

## 版本

`V16.1.5`（适配 ESP32 Arduino 核心 3.x，重试次数默认 0，同步扫描，热点防闪断，控制页减负）

## 作者

高高 · 淘宝：<https://mtools.taobao.com>

## 第三方组件与许可

本仓库中的**原创代码**采用 **MIT License**（见 [LICENSE](LICENSE)）。项目中使用的第三方组件归其各自作者所有，遵循其各自许可：

- **xiaozhi-mcp** — 作者 toddpan，<https://github.com/toddpan/xiaozhi-esp32-mcp>
  - 本仓库**不包含**该库源代码，仅通过 `#include <WebSocketMCP.h>` 引用。
  - 使用与再分发时，请保留其版权与许可声明，并遵守其仓库中的许可条款。
- **ArduinoJson** — MIT，作者 Benoit Blanchon。
- **arduinoWebSockets（WebSocketsClient）** — LGPL-2.1，作者 Markus Sattler。
- **ESP32 Arduino Core** — LGPL-2.1，随 Espressif 发行。

完整说明见 [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md)。

> 本项目与「小智」官方无隶属关系，「小智」相关名称与商标归其权利人所有。

## 免责声明

本项目仅供学习与交流。继电器用于市电等强电负载时，请务必做好电气隔离与安全防护，因使用不当造成的任何损失由使用者自行承担。
