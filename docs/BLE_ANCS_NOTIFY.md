# ESP32 BLE 消息提醒（ANCS）实现与移植指南

> 把 ESP32（本项目为 M5Cardputer / ESP32-S3）做成"蓝牙手环式"的 iPhone 消息提醒器：
> 手机来通知 → 设备亮屏弹窗显示 App 名/标题/正文，可按 App 过滤、留存浏览。
>
> 本文是从 `Cardputer_CatM` 工程里提炼的**可移植实现笔记**，读完应能照着在别的 ESP32 工程里复刻。
> 对应代码：`ble_ancs.ino`（BLE/ANCS 全部）、`notify.ino`（队列/过滤/弹窗）、主文件 `Cardputer_CatM.ino`（全局变量、loop 调度）。

---

## 0. 一句话原理

iPhone 把自己的系统通知通过 **ANCS（Apple Notification Center Service）**这个标准 GATT 服务暴露出来。
**iPhone 是 GATT Server，配件（我们）是 GATT Client。** 我们配对订阅后，iOS 主动把通知推给我们。
这是所有第三方手环接 iOS 通知的唯一正路（iOS 不需要你写 App，但配对触发需要一点手段，见坑 §6.2）。

安卓**没有 ANCS 等价物**，必须自写 App（NotificationListenerService → 自定义 BLE）或蹭 Gadgetbridge 协议。本文只讲 iPhone。

---

## 1. 选型

| 项 | 选择 | 理由 |
|---|---|---|
| 蓝牙类型 | **BLE**（非经典蓝牙） | ESP32-S3 只有 BLE 无 Classic；ANCS 本身就是 BLE |
| 协议栈 | **NimBLE-Arduino 1.4.3** | 比 core 自带 Bluedroid 省一半 RAM、flash 只 +170KB；且需要它的底层 C API |
| 配对 | **Just Works + bonding** | ANCS 要求加密链路；无屏无键用 NoInputNoOutput |

> NimBLE-Arduino 装在 `~/Arduino/libraries`，与 arduino-esp32 2.1.4 兼容。
> 关键：ANCS 的服务发现 / 订阅 / 收 notify 都要用 NimBLE 的**底层 host C API**（`ble_gattc_*`、`ble_gap_event_listener_*`），Arduino 包装类 `NimBLEClient` 在"本机是 Server、又要当 Client 收对端 notify"这个混合角色下不够用（见坑 §6.5）。

---

## 2. 整体架构

设备同时扮演两个角色：

```
┌─────────────── ESP32 ───────────────┐
│ 角色A: BLE Peripheral (广播+被连+配对)│  ← iOS 作 Central 来连我们
│   NimBLEServer + 广播(带ANCS solicit) │
│                                       │
│ 角色B: GATT Client (发现/订阅 iOS ANCS)│  ← 连上后我们反向去读 iOS 的 ANCS 服务
│   ble_gattc_* 底层 API                │
└───────────────────────────────────────┘
        ↕  iPhone (GATT Server, 暴露 ANCS)
```

数据流：
```
iOS 来通知
  → Notification Source 特征 notify(8字节: EventID/Flags/Category/Count/UID)
  → 我们向 Control Point 写 GetNotificationAttributes(要 AppID/Title/Message)
  → iOS 通过 Data Source 特征 notify 回数据(可能跨多包)
  → 解析齐 → (可选)再写 GetAppAttributes 取 App 显示名
  → notifInject() 入队 + 置标志 → 主任务亮屏弹窗
```

---

## 3. ANCS 的 UUID（照抄即可）

```cpp
// Service 7905F431-B5CE-4E99-A40F-4B1E122D00D0
// 注意 ble_uuid128_t 是【小端】字节序，下面已经倒好序
static const ble_uuid128_t ANCS_SVC_UUID = BLE_UUID128_INIT(
  0xD0,0x00,0x2D,0x12,0x1E,0x4B,0x0F,0xA4,0x99,0x4E,0xCE,0xB5,0x31,0xF4,0x05,0x79);
// Notification Source 9FBF120D-... (notify)  —— iOS 推"有新通知/通知被删"
static const ble_uuid128_t ANCS_NS_UUID = BLE_UUID128_INIT(
  0xBD,0x1D,0xA2,0x99,0xE6,0x25,0x58,0x8C,0xD9,0x42,0x01,0x63,0x0D,0x12,0xBF,0x9F);
// Control Point 69D1D8F3-... (write)  —— 我们写命令要详情
static const ble_uuid128_t ANCS_CP_UUID = BLE_UUID128_INIT(
  0xD9,0xD9,0xAA,0xFD,0xBD,0x9B,0x21,0x98,0xA8,0x49,0xE1,0x45,0xF3,0xD8,0xD1,0x69);
// Data Source 22EAC6E9-... (notify)  —— iOS 回详情数据
static const ble_uuid128_t ANCS_DS_UUID = BLE_UUID128_INIT(
  0xFB,0x7B,0x7C,0xCE,0x6A,0xB3,0x44,0xBE,0xB5,0x4B,0xD6,0x24,0xE9,0xC6,0xEA,0x22);
```

---

## 4. 启动与广播（`bleStart()`）

```cpp
setCpuFrequencyMhz(80);                 // ★必须 80MHz，见坑 §6.1
NimBLEDevice::init("Cardputer");
NimBLEDevice::setPower(ESP_PWR_LVL_P9);
NimBLEDevice::setSecurityAuth(true, false, true);   // bonding, no-MITM, SC
NimBLEDevice::setSecurityIOCap(BLE_HS_IO_NO_INPUT_OUTPUT);  // Just Works
bleServer = NimBLEDevice::createServer();
bleServer->setCallbacks(new BleServerCb());

// 注册全局 GAP 监听以接收 iOS 的 notify（关键，见坑 §6.5）
ble_gap_event_listener_register(&ancsListener, ancsGapListener, NULL);

// 广播 payload（31 字节硬限制！）
NimBLEAdvertising *adv = NimBLEDevice::getAdvertising();
adv->setMinInterval(0x30);  adv->setMaxInterval(0x60);   // ~30-60ms 快广播，重连快
NimBLEAdvertisementData advData;
advData.setFlags(0x06);
advData.setName("Cardputr");                 // 名字进【主包】，iOS 设置里才显示
// AD type 0x15 = 128-bit service *solicitation*（不是 0x07 service list！）
static const uint8_t ancsSol[18] = { 0x11, 0x15, /* ANCS UUID 小端 16B */ ... };
advData.addData(std::string((const char*)ancsSol, sizeof(ancsSol)));
adv->setAdvertisementData(advData);
adv->start();
```

**广播 payload 算账（务必背下来）**：`flags(3) + name(2+8) + solicitation(2+16) = 31`，正好顶满。
- 名字要**压到 8 字符**才塞得下，且**必须在主包**（不是 scan response），否则 iOS 设置→蓝牙里看不到名字。
- **solicitation（AD type 0x15）也必须在主包**，iOS 才会把本机当"可配对的通知设备"。
- 外观（appearance 0x00C0 手环样）这种非必需的放 **scan response**。
- 验证手段：开机串口会打印 `[BLE] advPayload: 02 01 06 09 09 'Cardputr' 11 15 <UUID>...(31 B)`，逐字节核对。

---

## 5. 配对 → 发现 → 订阅 全流程（`BleServerCb` + `ancs*`）

### 5.1 配对（一次性，bond 持久化到 NVS）
```cpp
void onConnect(..., ble_gap_conn_desc *desc) {
  bleState   = BLE_CONNECTED;
  ancsConn   = desc->conn_handle;              // 立即记句柄（建链看门狗要用）
  ancsConnMs = millis();
  // ★连上即主动发起加密——无论本机有无 bond（ANCS 配件的标准做法）：
  //   - 双方 bond 匹配 → iOS 用已存 LTK 秒加密；
  //   - 本机有 bond 但 iOS 已"忘记设备"（单边失配）→ iOS 转为发起全新配对 →
  //     我方触发 BLE_GAP_EVENT_REPEAT_PAIRING，NimBLE 库只删这个失配对端旧 bond
  //     并就地重配，几秒自愈，无需手动清 bond。
  // 切勿"已 bond 就被动空等 iOS 加密"——那会卡死成"等iOS加密"幽灵态（见坑 §6.6）。
  NimBLEDevice::startSecurity(desc->conn_handle);
  bleUiDirty = true;                           // ★不要在这里画屏！见坑 §6.7
}
void onAuthenticationComplete(desc) {
  if (desc->sec_state.encrypted) {             // 加密成功 → 安排延迟发现
    ancsConn = desc->conn_handle;
    ancsRetries = 0;
    ancsRetryAt = millis() + 1500;             // ★延迟 1.5s，见坑 §6.3
  }
}
```

### 5.2 服务发现（加密后，延迟 + 重试）
```cpp
// blePoll() 在主 loop 调，到点触发：
if (ancsRetryAt && millis()>=ancsRetryAt && bleState==BLE_CONNECTED)
  ble_gattc_disc_svc_by_uuid(ancsConn, &ANCS_SVC_UUID.u, ancsSvcDiscCb, NULL);

// 回调：找到记 start/end handle；没找到(EDONE 且未找到)则 2s 后重试，最多 8 次
```

### 5.3 特征发现 + 订阅
```cpp
ble_gattc_disc_all_chrs(conn, svcStart, svcEnd, ancsChrDiscCb, NULL);
// 回调里用 ble_uuid_cmp 匹配 NS/CP/DS，记各自 val_handle
// 发现结束后订阅 notify：写 CCCD（= val_handle + 1）值 {0x01,0x00}
ble_gattc_write_flat(conn, ns_val_handle + 1, {0x01,0x00}, 2, NULL, NULL);  // 订 NS
ble_gattc_write_flat(conn, ds_val_handle + 1, {0x01,0x00}, 2, NULL, NULL);  // 订 DS
```

### 5.4 收 notify（全局监听，不经 NimBLEServer）
```cpp
static int ancsGapListener(ble_gap_event *ev, void*) {
  if (ev->type == BLE_GAP_EVENT_NOTIFY_RX) {
    uint16_t h = ev->notify_rx.attr_handle;
    os_mbuf_copydata(ev->notify_rx.om, 0, len, buf);   // OS_MBUF_PKTLEN 取长度
    if      (h == ancsNS_h) ancsOnNotifSrc(buf, len);
    else if (h == ancsDS_h) ancsOnDataSrc(buf, len);
  }
  return 0;
}
```

### 5.5 请求详情 / 解析
- **Notification Source（8 字节）**：`EventID(1) Flags(1) Category(1) Count(1) UID(4小端)`。
  EventID==0 (Added) 才处理。收到后向 Control Point 写：
  ```
  GetNotificationAttributes: 0x00 + UID(4) + [0x00](AppID) + [0x01,len16](Title) + [0x03,len16](Message)
  ```
- **Data Source**：响应可能**跨多个 notify 包**，要累积到一个 buffer（本项目 `dsBuf[400]`）。
  首字节是 CommandID：`0`=GetNotificationAttributes 响应，`1`=GetAppAttributes 响应。
  解析格式：`cmd(1) + UID(4) + (attrId(1) len(2小端) data...)*`。
- **App 显示名**（可选，把 bundleid 变"微信"）：拿到通知详情后，若该 App 没缓存显示名，
  再向 Control Point 写 `GetAppAttributes: 0x01 + appId\0 + 0x00(DisplayName)`，
  Data Source 回 cmd=1 的响应里取 Display Name，然后才 `notifInject`。

---

## 6. 坑（移植时重点看这一节）

### 6.1 ★ CPU 必须 80MHz，10MHz 下 BLE 直接死
低功耗模式把 CPU 降到 10MHz 时，`NimBLEDevice::init` 会触发 **IWDT 死机**，且射频根本不工作（iPhone 搜不到）——和 ESP32 用 PLL 的外设（如 I2S 麦克风）同一类问题。
**对策**：`bleStart()` 开头强制 `setCpuFrequencyMhz(80)`；启停顺序铁律——"**先升频再 start，先 stop 再降频**"。BLE 常开就意味着 CPU 常驻 80MHz，续航要据此评估。

### 6.2 ★ iOS 16+ / iOS 26 不会自动在"设置→蓝牙"列出你的设备
网上"广播 ANCS solicitation 后 iPhone 设置里直接出现可配对"的教程是 **iOS 9-13 时代**的，现在失效。
现代 iOS **不会**自动把仅广播 solicitation 的第三方外设列进设置。市售手环靠**配套 App** 用 CoreBluetooth 主动 connect 来触发系统配对。
**首次配对实操**（无配套 App 时）：用手机上的 **nRF Connect** 扫到设备 → 点 Connect，iOS 借此把设备加入系统蓝牙；这时设备 `onConnect` 里 `startSecurity` 主动发起配对 → iOS 弹配对请求 → 确定 → bond 建立（NVS 持久化）。**一次性**，之后 iOS 记住会自动重连。

### 6.3 ★ ANCS 只在"iOS 系统发起的连接"上暴露，且 GATT 表就绪要时间
- 用 **nRF Connect（第三方 App）连接** → ANCS 发现返回 **EDONE(status 14) 找不到**，因为 ANCS 只在**系统自己**发起的连接上暴露，不给 App 的连接。
  → 配对(bond)后**断开 nRF**，让 iOS 系统**自动重连**（bonded + 广播 solicitation 会触发），系统连接上才有 ANCS。
- 即便是系统连接，**加密完成后 iOS 的 GATT 表（含 ANCS）也需要时间才就绪**。
  → 不能在 `onAuthenticationComplete` 里立刻发现。**延迟 1.5s 再发现，没找到则每 2s 重试最多 8 次**（本项目用 `ancsRetryAt` 调度，`blePoll()` 在主 loop 到点触发）。这套对用户无感、全自动。

### 6.4 订阅时 iOS 会弹"是否允许读取通知"授权
系统连接订阅 ANCS 时，iPhone 弹"是否同意读取系统通知"——**点同意后才会推送**。App 连接走不到这步。

### 6.5 ★ NimBLEServer 不转发对端的 NOTIFY_RX
本机是 Server，却要当 Client 收 iOS（对端）的 notify。NimBLE 的 NOTIFY_RX 只在 `NimBLEClient.cpp` 里处理，`NimBLEServer` 不转发。
**不改库的解法**：用 NimBLE 全局 GAP 监听 `ble_gap_event_listener_register(&listener, cb, NULL)`（bleStart 里注册一次），回调里判 `event->notify_rx.attr_handle` 路由到 NS/DS 处理。与 NimBLEServer 并存，零改库。

### 6.6 ★★ onConnect 必须**无条件** startSecurity —— 单边 bond 失配靠 REPEAT_PAIRING 自愈
> ⚠️ 本节是踩了一整天"全程断联"才纠正过来的，和老教程（包括本文早期版本）说的相反，**别再改回"已 bond 就不主动加密"**。

**反面教训**：曾以为"已 bond 时 `onConnect` 别再 `startSecurity`，等 iOS 自动加密"。结果某天 iOS 侧 bond 丢了（系统升级 / "忘记此设备" / 偶发），本机 bond 还在 → **单边失配**：iOS 来连，我方傻等"iOS 自动加密"，而 iOS 在等我方配对，**双方互等 → 卡死"等iOS加密"幽灵态**，连一下就断、整天收不到通知，关开蓝牙也没用。

**正解（标准做法）**：`onConnect` 里**无条件** `startSecurity(conn_handle)`：
- 双方 bond 匹配 → iOS 用已存 LTK 秒加密，`onAuthenticationComplete(enc=1)`，毫无副作用（不会"撞车"，这是早期的误解）；
- 单边失配 → iOS 改为发起全新配对 → 我方收到 **`BLE_GAP_EVENT_REPEAT_PAIRING`**。NimBLE 库默认就处理它（`NimBLEServer.cpp` 调 `ble_store_util_delete_peer()` **只删这一个失配对端**的旧 bond，返回 `BLE_GAP_REPEAT_PAIRING_RETRY` 就地重配）→ **几秒自愈、重订 ANCS、通知恢复，全自动**。

这就是市售手环"iPhone 忘记设备后重连能自己恢复、从不要你去手环上手动解绑"的机制——**不需要、也绝不要**写"连续失败 N 次就 `deleteAllBonds()` 清全部配对"这种偷懒补丁（会误删其它正常配对）。`deleteAllBonds()` 只留给调试时手动清。

**配套的死链兜底（看门狗）**：万一握手彻底卡住（链路死了但 `onDisconnect` 没触发的幽灵态），靠一个 30s 看门狗强制断开重广播让 iOS 重连重走——但**只在"本会话从未订阅成功"时计时，订上即永久解除**，所以不会动正常的空闲连接。详见 §6.11。

### 6.7 ★★ BLE 回调跑在 BLE host task，绝对不能碰 LCD / 共享画布
`onConnect/onDisconnect`、ANCS notify 回调都在 **BLE host task** 执行。若在里面直接 `drawXxx()` 推屏，会和主 loop 的画屏**同时写同一条 SPI 总线 / 同一个 canvas** → **整屏错位/花屏**。
（本项目曾现：重启后 iPhone 自动重连，`onConnect` 撞上开机画屏 → 错位；重启前关蓝牙就不现，完美对上。）
**铁律**：所有 BLE/ANCS 回调**只改 `volatile` 标志或写字符 buffer，绝不直接画屏**。主 loop 检测标志再画：
```cpp
// 回调里：bleUiDirty = true;  notifPending = true;  （仅置标志）
// 主 loop 里：
if (bleUiDirty) { bleUiDirty=false; if (screenOn && !弹窗中 && !浏览中) drawMain(); }
if (notifPending){ notifPending=false; 亮屏+弹窗; }
```
同理 `notifInject` 在 host task 调，只入队 + 置 `notifPending`，不碰 LCD。

### 6.8 重连"补推/重弹"：用 UID 去重，不要看 PreExisting 标志
ANCS 重连时，iOS 会把**通知中心里现存的所有通知**统统以 `Added + PreExisting(EventFlags bit2=0x04)` 重推一遍。
这一批里**既有**"重启前已看过的旧消息"，**又有**"断链期间来的、还没看过的新消息"——**两者标志相同，无法用 PreExisting 区分**。
- 若一刀切过滤 PreExisting：重启不刷屏，但**断链期间漏的消息也补不回来**。
- 正解：**按 NotificationUID（每条稳定）去重**。维护"已处理 UID"环形表（本项目 32 条）：
  - UID 已见过 → 跳过（不重弹）。
  - UID 没见过：
    - 若 PreExisting **且**"本次开机第一个 ANCS 会话" → 静默吸收（只记 UID 不弹），避免**重启刷屏**。
    - 否则（实时新消息 / 运行中断链重连补推）→ 正常弹。
  - "首会话"标志在第一次 `onDisconnect` 后置 false，`bleStart` 时重置 true。

效果：离远断链重连能补推断链期间的新消息且不重复，cardputer 重启也不会把通知中心一堆旧的全弹出来。
代价：开机首连那一刻通知中心里"恰好你还没看过的"会被一起静默掉（开机无从判断已读），可接受。

### 6.9 黑屏来消息"亮一瞬立刻黑"——息屏逻辑冲突
黑屏时来消息，弹窗代码只 `screenWake()` 但没刷新 `lastKeyTime`，于是普通自动息屏判定
`millis() - lastKeyTime > screenOffSec` 立刻成立，~50ms 内把屏掐灭，弹窗自己的超时根本没机会跑。
**对策**：普通自动息屏条件加 `&& !notifShowing`，弹窗期间的超时交给弹窗自己的 `notifHideAt` 管。

### 6.10 iOS 蓝牙地址随机化（RPA）——天然无需处理
iOS 作为 central 用 **RPA（Resolvable Private Address）**，约每 15 分钟换一次底层地址。**但这对我们透明**，因为：
1. **bonding 时交换了 IRK**，存进 NVS；iOS 用新 RPA 来连时，NimBLE host 用 peer IRK 解析出"还是那台已绑定设备"，直接用已存 LTK 重建加密，不重新配对。这正是重启能自动重连的原因。
2. **全程用 `conn_handle`，从不用 MAC**：ANCS 发现/订阅/写/收全基于本次连接的 conn_handle；`onConnect` 判首配靠 `getNumBonds()`（身份计数），都与地址无关。
3. 我们自己（peripheral）**没开 privacy**，身份地址固定，iOS 每次都找得到我们。

唯一"认不出"的情况不是地址轮换，而是 **bond 丢失**（deleteAllBonds / 擦 NVS / 配对没成功）——那会退回"未配对、需重配"，不是地址错乱。**结论：不用为地址随机化写任何代码。**

### 6.11 建链看门狗：只兜"幽灵态"，不动正常空闲连接
极少数情况下链路实际已死，但 `onDisconnect` **没触发**（射频卡死 / 监督超时没正常踢链路）→ 设备自以为还 `CONNECTED`、停了广播 → iPhone 既看不到也连不上、通知全无。光靠 §6.6 的自愈够不着这种"连着但死了"。

**对策**：一个**建链超时看门狗**，`onConnect` 起算，30s 内若没成功订上 ANCS，就 `disconnect()` 强制断开 → 触发 `onDisconnect` → 重新广播 → iOS 重连重走加密/发现/订阅（单边失配那一路自然走 §6.6 的 REPEAT_PAIRING）。

**关键设计：只在"本会话从未订阅成功"（`bleSubbed==false`）时计时，订上即永久解除**——
```cpp
// 订阅成功回调里：bleSubbed = true;   // → 看门狗对本连接彻底失效
// onDisconnect / bleStart 里：bleSubbed = false;  // 下个会话重新起算
// blePoll() 主 loop：
if (bleState==BLE_CONNECTED && !bleSubbed && ancsConnMs
    && (int32_t)(millis()-ancsConnMs) >= 30000) {
  ancsConnMs = 0;                  // 防重复触发
  bleServer->disconnect(ancsConn); // 断→重广播→iOS重连重走
}
```
- ✅ **健康连接订上 ANCS 后空闲再久也不会被断**（`bleSubbed=true` → 永不计时）——所以**不是**"每分钟重连一次"，正常人几小时没消息也稳连不掉。
- ✅ 覆盖：握手卡死 / ANCS 发现失败 / 上面那种 `onDisconnect` 没触发的幽灵态。
- ⚠️ 判据陷阱：`stat`/`bleState` 报 `CONNECTED` **不等于链路真活**，唯一真判据 = **发条通知看弹不弹**。

> 实测副收益：把这套"无条件加密 + 自愈 + 看门狗"修好、链路全天稳连后，**功耗反而降了约 17%**（续航 ~13.4h→~16h）——因为旧版那种"连一下就断→重广播→再连"的 churn，广播和反复建链本身比稳态连接更费电。

---

## 7. 线程模型小结

| 上下文 | 能做 | 不能做 |
|---|---|---|
| BLE host task（所有 BLE/ANCS 回调） | 改 `volatile` 标志、写字符 buffer、入队、调 `ble_gattc_*` | ★碰 LCD / 画布、长阻塞、（尽量少）写 NVS |
| 主 loop（主任务） | 画屏、亮/息屏、读标志做 UI、轮询 `blePoll()` | — |

跨任务通信全靠 `volatile` 标志：`notifPending`（来通知）、`bleUiDirty`（连接状态变化要重画）、`ancsDbg[]`（调试状态字符串，UI 直接显示）。

---

## 8. 移植 Checklist

1. 装 NimBLE-Arduino（与你的 arduino-esp32 版本兼容的版本）。
2. 抄 §3 的 4 个 UUID、§4 的广播 payload（注意 31 字节、名字进主包、solicitation 进主包）。
3. `bleStart` 开头 `setCpuFrequencyMhz(80)`；启停遵守"先升频后 start / 先 stop 后降频"。
4. `setSecurityAuth(true,false,true)` + `IOCap NO_INPUT_OUTPUT`；`onConnect` 里**无条件** `startSecurity`（单边 bond 失配靠库的 `REPEAT_PAIRING` 自愈，§6.6）；配 30s 建链看门狗兜幽灵态（§6.11）。
5. `ble_gap_event_listener_register` 注册全局监听收对端 notify（§6.5）。
6. `onAuthenticationComplete(enc)` → 安排 `ancsRetryAt = now+1500`；`blePoll()` 到点发现、EDONE 未找到则 2s 重试 ≤8 次（§6.3）。
7. 发现 NS/CP/DS → 写 CCCD(`val_handle+1`,`{01,00}`) 订阅 → NS 收到 Added 写 GetNotificationAttributes → DS 累积解析 →（可选 GetAppAttributes 取显示名）→ 入队。
8. **所有回调只置标志，UI 一律主 loop 画**（§6.7）。
9. UID 去重 + 开机首会话吸收（§6.8）；息屏条件排除弹窗期（§6.9）。
10. 首次配对：nRF Connect 连一下触发系统配对（§6.2）；之后自动重连。

---

## 9. 调试手段备忘

- **设备侧**：回调写 `volatile char ancsDbg[48]`，在某页底部实时显示（摆脱串口复位坑）。开机串口打印广播 payload 逐字节核对。
- **主机侧（Ubuntu）**：`sudo rfkill unblock bluetooth`；Python venv 装 `bleak` 扫描/连接验证设备可被发现/可连接（onConnect/onDisconnect 回调正常）。
- **坑**：用 pyserial 的 DTR/RTS 脉冲读串口会复位 ESP32、打断正在进行的 BLE 连接——调试 BLE 时改用屏幕状态行，别靠串口复位读日志。

---

*整理自 Cardputer_CatM 工程的 BLE 通知功能开发（2026-06）。代码：`ble_ancs.ino` / `notify.ino` / `Cardputer_CatM.ino`。*
