# Cardputer CatM 多功能固件

[M5Cardputer](https://docs.m5stack.com/en/core/Cardputer)（ESP32-S3）+ Cat-M 蜂窝模块（SIM7080G）的多功能随身终端固件。通过蜂窝网络连接自建后端，集成了数据看板、AI 对话、消息提醒等功能，全程离网可用。

## 功能

| 页面 | 功能 |
|---|---|
| Claude / DGX / Home | 通过蜂窝 HTTPS 拉取自建 IoT 接口的数据看板 |
| Chat | 直连 agent 后端的 AI 对话，**离线拼音输入法**（实体键盘打中文） |
| Notify | **BLE 消息提醒**：作蓝牙外设接 iPhone 通知（ANCS），来消息亮屏弹窗、按 App 过滤、留存浏览；标题单行截断、emoji 转义为 `[名称]`、单边解绑后自动重配（REPEAT_PAIRING 自愈）全天稳连 |
| Power | RTC 环形缓冲记录电压曲线，估算功耗 |
| OTA | 通过蜂窝网络从自建服务器在线升级固件 |

## 代码结构

固件按功能拆成多个 `.ino`，Arduino 编译时同目录自动拼接为同一编译单元（共享全局变量/前向声明，无需 `.h` extern）。

| 文件 | 内容 |
|---|---|
| `Cardputer_CatM.ino` | 主：`#include`/`#define`、全局变量、`setup()`/`loop()`、前向声明区 |
| `net_dtu.ino` | 蜂窝 AT 指令、数据拉取/解析、透传 |
| `ui.ino` | 主界面、顶栏、各页绘制、设置页、亮/息屏 |
| `chat.ino` | agent 对话、离线拼音输入法、base64 |
| `ble_ancs.ino` | BLE 消息提醒（ANCS）全部逻辑 → 详见 [docs/BLE_ANCS_NOTIFY.md](docs/BLE_ANCS_NOTIFY.md) |
| `notify.ino` | 通知队列、App 过滤、弹窗、消息浏览 |
| `ota.ino` | 蜂窝 OTA 升级 |
| `powerlog.ino` | 电量曲线记录 |
| `pinyin_ime.h` | 离线拼音词典（由 `tools/gen_pinyin.py` 生成） |
| `partitions.csv` | 自定义分区表：保 OTA、砍 SPIFFS、app 各 ~3.94MB |

## 文档

- [docs/BLE_ANCS_NOTIFY.md](docs/BLE_ANCS_NOTIFY.md) — ESP32 接入 Apple ANCS 的完整实现/移植指南（原理、UUID、广播 payload、配对/发现/订阅全流程、连接稳定性/单边失配自愈、坑表、线程模型、移植 checklist）。
- [docs/ESP_IDF_MIGRATION.md](docs/ESP_IDF_MIGRATION.md) — Arduino → ESP-IDF 迁移评估：能否靠 light sleep 砍掉 BLE 常开功耗。结论：StampS3 无 32.768kHz 晶振，BLE 连接态 light sleep 走不通，净收益≈0。

## 构建 & 烧录

### 1. 配置私密信息
源码不含真实密钥/域名。首次构建前：

```bash
cp secrets.h.example secrets.h
# 编辑 secrets.h，填入你的 APN / 服务器域名 / API Key / persona UUID
```

`secrets.h` 已被 `.gitignore` 忽略，不会入库。

### 2. 依赖
- Arduino IDE 1.8.19 + [M5Stack ESP32 board package](https://github.com/m5stack/M5Stack) 2.1.4
- 库：M5Cardputer、M5GFX（内置 efontCN 中文字体）、[NimBLE-Arduino](https://github.com/h2zero/NimBLE-Arduino) 1.4.3
- 分区方案选 **custom**（用本仓库的 `partitions.csv`）

### 3. 编译/烧录
```bash
./build.sh            # 仅编译
./build.sh -f /dev/ttyACM0   # 编译并烧录到指定串口
```
> `build.sh` 里的 Arduino/esptool 路径请按你的环境修改。

## 硬件
- M5Cardputer（ESP32-S3，240×135 LCD，实体键盘，1520mAh 电池）
- Cat-M / NB-IoT 模块（SIM7080G），UART 连接
- BLE 消息提醒需 CPU 常驻 80MHz（详见 BLE 文档）

## License

[MIT](LICENSE) © 2026 Duan Weiye
