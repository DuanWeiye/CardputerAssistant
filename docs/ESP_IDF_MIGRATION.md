# Cardputer 固件 Arduino → ESP-IDF 迁移评估

> 调查日期 2026-06-09。目的:评估把固件从 Arduino(m5stack esp32 core 2.1.4)迁到 ESP-IDF,
> 能否解锁 **light sleep** 以砍掉"CPU + BLE 常开"那 ~55mA 的功耗大头,把续航撑到一天。
> **结论先行:这条路在 Cardputer / StampS3 硬件上基本走不通——卡在硬件,不是软件。**

---

## TL;DR(给赶时间的自己)

| 问题 | 结论 |
|---|---|
| 迁 ESP-IDF 技术上可行吗? | ✅ 可行。arduino-as-IDF-component 能保留 M5GFX/NimBLE/M5Unified,只换构建系统 + 自定义 sdkconfig。 |
| 迁过去能开 light sleep 吗? | ⚠️ 配置上能开(`PM_ENABLE` + tickless + BT modem sleep),但…… |
| **BLE 连着时能真正省电吗?** | ❌ **不能。** ESP32-S3 要"BLE 保持连接 + light sleep"**必须有外置 32.768kHz 晶振**,而 **StampS3 板上没有这颗晶振**(原理图实测确认,只有 1 颗 40MHz 主晶振)。内部 RC(136kHz)精度不够,**官方明确不支持 central/peripheral 连接**,只能广播/扫描。 |
| 那迁移的净收益? | 对"BLE 通知器撑一天"这个目标 ≈ **0**。投入(全套构建迁移 + BLE 调稳风险)远大于回报。 |
| 建议 | **暂不迁移。** 省电继续走非重编路线(蜂窝驻车已做),或考虑硬件改/换思路。详见末节。 |

---

## 一、决定性发现:StampS3 没有 32.768kHz 晶振

### 1.1 硬件实证(原理图)
拉了官方原理图 `Sch_M5StampS3_v0.2.pdf`(逐图判读 ESP32 区):
- 板上**只有 1 颗晶振 X1 = 40MHz**(主晶振),接 `XTAL_40M_P`(pin54)/`XTAL_40M_N`(pin53),
  负载电容 C9=10pF、C14=12pF。
- `XTAL_32K_P`(pin51 = GPIO15)/ `XTAL_32K_N`(pin52 = GPIO16)**没有接任何晶振**,
  而是直接引到 STAMP-S3M 排针当**普通 GPIO15/GPIO16** 用。
- → **结论:StampS3 物理上没有 32.768kHz 低速晶振。**

### 1.2 软件侧旁证(本机 m5 core sdkconfig)
`~/.arduino15/packages/m5stack/.../esp32s3/sdkconfig` 实测:
```
CONFIG_ESP32S3_RTC_CLK_SRC_INT_RC=y          # 用内部 RC,不是外置晶振
# CONFIG_ESP32S3_RTC_CLK_SRC_EXT_CRYS is not set
# CONFIG_PM_ENABLE is not set                # 电源管理关
# CONFIG_BT_CTRL_MODEM_SLEEP is not set      # BT modem sleep 关
CONFIG_BT_CTRL_SLEEP_CLOCK_EFF=0
```
M5 自己的默认就是内部 RC,反向印证了硬件没晶振(有的话官方会选 EXT_CRYS)。

---

## 二、为什么"没 32k 晶振"就堵死了 BLE light sleep

ESP32-S3 的蓝牙控制器低功耗时钟(BT LP clock)只有三种选择,官方
[BLE 低功耗指南](https://docs.espressif.com/projects/esp-idf/en/stable/esp32s3/api-guides/low-power-mode/low-power-mode-ble.html)
写得很死:

| BT LP 时钟源 | 能否维持 BLE 连接 | light sleep 省电 |
|---|---|---|
| 主晶振 40MHz | ✅ 能 | ❌ 几乎不省(40MHz 晶振 light sleep 期间得一直供电) |
| **外置 32.768kHz 晶振** | ✅ 能 | ✅ **真省**(连接事件之间深度休眠)——**但本板没有** |
| 内部 RC 136kHz | ❌ **不支持连接**(只能 ADV/scan) | — |

还有两个坑(官方原文):
- 内部 136kHz RC **精度不满足 BLE,明确"不支持 central/peripheral 角色的连接"**。
- 就算 menuconfig 里硬选了"外置 32k",**BLE 初始化时检测不到晶振会自动退回主晶振**,
  结果是 light sleep 下出现"意料之外的高电流"。

ESP32-S3 没有像某些芯片那样可用 `RC_FAST_D256`(8MD256≈31.25kHz)给 BLE 连接当 LP 时钟的官方支持。

→ **净意思:在 StampS3 上,BLE 一旦连着,要么用主晶振(等于不省),要么根本连不稳。
"BLE 常连 + light sleep 深度省电"这条对我们这块板不成立。** 而我们的通知器恰恰要 BLE 全程连着。

---

## 三、迁移本身的可行性 & 工作量(假设真要迁)

技术上能迁,路径清晰,但既然收益≈0,这里只做存档:

- **路径**:arduino-as-IDF-component(`framework-arduinoespressif32` 作为组件),
  保留现有 .ino 逻辑(改成 .cpp + `setup()/loop()`),换 CMake 构建 + 自定义 `sdkconfig.defaults`。
- **库可用性**:
  - M5GFX / M5Unified:官方在 ESP Component Registry 有(`m5stack/m5unified`),
    或把 M5GFX/M5Unified 仓库丢进 `components/` 加 `idf_component_register(... REQUIRES "arduino")`。✅
  - NimBLE-Arduino:可用,但与 Arduino 同用要在 `project/CMakeLists.txt` 加
    `add_compile_definitions(ARDUINO_ARCH_ESP32=1)`,否则 Arduino 会提前释放 BLE 内存。⚠️ 已知坑。
  - 键盘/电池(M5Cardputer):M5Unified 已覆盖。
- **分区/OTA**:`partitions.csv` 要重做(现有 custom 8MB 表),OTA 逻辑沿用。
- **工作量估**:中等偏大(构建系统全换 + 逐文件迁 + 调 sdkconfig + 回归测全部页面/BLE/蜂窝)。
- **风险**:BLE 时序/连接稳定性回归、sdkconfig 兼容坑、变砖(可 USB 全量刷回,可控)。

---

## 四、那续航到底还能怎么救(不迁移的前提下)

把"必须 BLE 常连"和"必须省电"放一起,在这块没有 32k 晶振的板子上是**硬约束冲突**。可选方向:

1. **蜂窝驻车(已做)**:CFUN=0 按需驻车已砍掉蜂窝那 ~55-60mA 的大头,先把这个实测一天的数据拿到,
   说不定续航已经够用,migration 的动机本身就消失了。← **优先级最高,先测。**
2. **硬件改:补焊 32.768kHz 晶振**到 GPIO15/GPIO16(XTAL_32K 引脚)+ 两颗负载电容。
   - 改完才谈得上 BLE light sleep,届时**配合 ESP-IDF 迁移**才有意义。
   - 代价:StampS3 引脚极小、贴片晶振手焊难度高、有损坏风险;且要先确认 Cardputer 上
     **GPIO15/16 是否被键盘矩阵/外设占用**(占用了就没法接晶振)。这是"想长期当低功耗通知器"才值得的投入。
3. **降 BLE 占空比**:周期性断开/重连 BLE(连着才耗电),但会漏掉断连期间的通知,与"可靠通知器"目标矛盾,不推荐。
4. **加大电池**:最省事的工程解。现 1520mAh,换更大容量基座/外接电池直接拉长续航,零软件风险。
5. **背光功耗复核**:Cardputer LCD 背光可达数十 mA,熄屏策略已有(90s);确认熄屏时背光真正断电,
   是性价比最高的一刀(不需迁移)。

---

## 五、最终建议

- **不迁 ESP-IDF**(就为 light sleep 而言)——硬件缺 32k 晶振,迁过去也省不到 BLE 那一半,投入产出严重不划算。
- **下一步**:先把**蜂窝驻车实测一天**的电量数据拿到(`log` 导出),用真实数字决定:
  - 若续航已接近一天 → 收工,迁移彻底搁置。
  - 若还差很多且坚持要 BLE 常连低功耗 → 才考虑"补焊 32k 晶振 + ESP-IDF 迁移"这套组合拳(且先确认 GPIO15/16 空闲)。
- 若只是想"能用一天" → 加大电池 / 抠背光 是零风险首选。

---

### 参考
- [ESP-IDF · BLE 场景低功耗指南(ESP32-S3)](https://docs.espressif.com/projects/esp-idf/en/stable/esp32s3/api-guides/low-power-mode/low-power-mode-ble.html)
- [ESP-IDF · Sleep Modes(ESP32-S3)](https://docs.espressif.com/projects/esp-idf/en/stable/esp32s3/api-reference/system/sleep_modes.html)
- [Arduino as an ESP-IDF component](https://docs.espressif.com/projects/arduino-esp32/en/latest/esp-idf_component.html)
- [StampS3 原理图 Sch_M5StampS3_v0.2.pdf](https://m5stack-doc.oss-cn-shenzhen.aliyuncs.com/522/Sch_M5StampS3_v0.2.pdf)
- 本机实证:`~/.arduino15/packages/m5stack/hardware/esp32/2.1.4/tools/sdk/esp32s3/sdkconfig`
