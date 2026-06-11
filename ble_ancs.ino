// ============================================================================
// ble_ancs.ino — BLE 消息提醒 (Apple Notification Center Service)
//
// 与主文件 Cardputer_CatM.ino 同目录, Arduino 编译时自动拼接为同一编译单元,
// 共享主文件的全局变量(bleState/bleEnabled/ancsDbg/notifPending 等)与前向声明。
//
// 角色: 本机作 BLE peripheral 广播(带 ANCS solicitation) + bonding 配对;
//       连上后作 GATT client 发现/订阅 iOS 的 ANCS, 收到通知 → notifInject。
// 关键坑见 ~/.../memory/project_ble_notify.md (CPU须80MHz/广播payload/iOS授权等)。
// ============================================================================

// ── ANCS 发现状态 (本模块私有) ──
static uint16_t ancsConn     = 0;          // ANCS 当前连接句柄
static uint32_t ancsRetryAt  = 0;          // 下次 ANCS 发现重试时刻 (0=无)
static int      ancsRetries  = 0;
static uint32_t connRelaxAt  = 0;          // 订阅完成后放松连接参数的时刻 (0=无), 省电
static bool     ancsSvcFound = false;

static NimBLEServer *bleServer = nullptr;

// ── ANCS service + 3 characteristics UUID (ble_uuid128 小端字节序) ──
static const ble_uuid128_t ANCS_SVC_UUID = BLE_UUID128_INIT(  // 7905F431-...
  0xD0,0x00,0x2D,0x12,0x1E,0x4B,0x0F,0xA4,0x99,0x4E,0xCE,0xB5,0x31,0xF4,0x05,0x79);
static const ble_uuid128_t ANCS_NS_UUID = BLE_UUID128_INIT(   // Notification Source 9FBF120D-...
  0xBD,0x1D,0xA2,0x99,0xE6,0x25,0x58,0x8C,0xD9,0x42,0x01,0x63,0x0D,0x12,0xBF,0x9F);
static const ble_uuid128_t ANCS_CP_UUID = BLE_UUID128_INIT(   // Control Point 69D1D8F3-...
  0xD9,0xD9,0xAA,0xFD,0xBD,0x9B,0x21,0x98,0xA8,0x49,0xE1,0x45,0xF3,0xD8,0xD1,0x69);
static const ble_uuid128_t ANCS_DS_UUID = BLE_UUID128_INIT(   // Data Source 22EAC6E9-...
  0xFB,0x7B,0x7C,0xCE,0x6A,0xB3,0x44,0xBE,0xB5,0x4B,0xD6,0x24,0xE9,0xC6,0xEA,0x22);

static uint16_t ancsSvcStart = 0, ancsSvcEnd = 0;
static uint16_t ancsNS_h = 0, ancsCP_h = 0, ancsDS_h = 0;   // 3 个 characteristic 的 value handle
static struct ble_gap_event_listener ancsListener;
static bool     ancsListenerReg = false;
static uint8_t  dsBuf[1300];                 // Data Source 响应累积 (大消息跨多个 notify; 留够 Message maxlen 1024 + 标题/appId/包头)
static int      dsLen = 0;

// ── ANCS 存活诊断 + 看门狗 ───────────────────────────────────────────────
// 已知坑(苹果 ANCS 规范+开发者论坛): 长连接后 iOS 可能"会话失效"——链路还连着、
// 服务还 active, 但通知彻底不推(常先刷一批 remove 再沉默)。规范明确 ANCS 以会话为
// 单位、不跨会话保存状态, 故恢复手段=结束旧会话开新会话(断开重连+重订阅)。
// 这里做主动存活探测: 定时向 Control Point 发一个无害的 GetAppAttributes(必装App),
// 若 Data Source 在超时内无应答 → 判定通道死 → 主动断开触发重连重订阅(几十秒自愈)。
static uint32_t ancsConnMs   = 0;    // 最近一次连接建立(诊断)
static uint32_t ancsActMs    = 0;    // 最近一次收到任何 ANCS 数据 NS/DS(诊断)
static uint32_t ancsNotifMs  = 0;    // 最近一次真正弹出通知(notify.ino 写, 诊断/显示)
static uint32_t ancsSubMs    = 0;    // 最近一次订阅完成(诊断)
static bool     ancsProbeOut = false;       // 存活探测应答未回
static uint32_t ancsProbeMs  = 0;           // 探测发出时刻
static uint32_t ancsNextProbe = 0;          // 下次探测时刻
static bool     ancsAppAttrPending = false; // 真·取App显示名请求在飞(用于和探测应答区分)
#define ANCS_PROBE_INTERVAL_MS  1200000UL   // 20min 发一次存活探测(几乎零成本)
#define ANCS_PROBE_TIMEOUT_MS   6000UL      // 探测 6s 无应答即判通道死(健康链路 <1s 必回)
#define ANCS_PROBE_APPID        "com.apple.MobileSMS"   // 必装App(信息), 用于探测必有应答

// ── 建链/订阅 看门狗(死链兜底)──────────────────────────────────────────────
// onConnect 后若长时间没订上 ANCS(链路死了 onDisconnect 没触发的幽灵态 / 加密迟迟不成 /
// 发现失败)→ 判死链, 强制断开重广播, 让 iOS 重连重走流程。健康路径 onConnect→subscribed ~5s,
// 故 30s 足够宽松。★只在"本会话从未订阅成功"(bleSubbed=false)时计时 → 订上后永久解除,
// 绝不误杀已订阅后长期空闲(无消息)的健康连接, 也不误伤 Service Changed 重发现(那时仍 true)。
// 注: 单边bond失配的自愈不靠这里, 而靠 onConnect 主动发起加密 → 触发库的 REPEAT_PAIRING(只删失配对端就地重配)。
#define BLE_SETUP_TIMEOUT_MS  30000UL
static bool    bleSubbed     = false;   // 本会话是否已成功订阅 ANCS

// ── 官方双保险: 订阅 GATT Service Changed(0x2A05) ─────────────────────────
// 苹果 ANCS 规范推荐: iOS 在 ANCS 发布/取消发布/GATT handle 变化时会 indicate
// Service Changed → 我们立刻重发现 ANCS 重订阅(几秒级, 比 20min 探测兜底快得多)。
// 与看门狗互补: SC 抓"GATT变了", 探测抓"iOS单纯不推了"。
static uint16_t gattSvcChangedH = 0;   // Service Changed 特征 value handle (0=未发现)
static uint16_t gattScSvcStart = 0, gattScSvcEnd = 0;
static uint32_t gattScDiscAt   = 0;    // 计划发现 Service Changed 的时刻 (0=无)
static volatile bool ancsRescanReq = false;   // 收到 SC indication → 请求主任务重发现 ANCS

// ── 已处理通知 UID 去重 (避免重连时 iOS 重推已弹过的通知; 同时能补推断链期间漏掉的) ──
#define SEEN_UID_MAX 32
static uint32_t seenUids[SEEN_UID_MAX];
static int      seenUidCount = 0;
static int      seenUidHead  = 0;               // 环形写入位置
static bool     ancsFirstSession = true;        // 本次开机后第一个 ANCS 会话: 静默吸收通知中心残留, 不弹

static bool uidSeen(uint32_t uid) {
  for (int i = 0; i < seenUidCount; i++) if (seenUids[i] == uid) return true;
  return false;
}
static void uidMark(uint32_t uid) {
  if (uidSeen(uid)) return;
  seenUids[seenUidHead] = uid;
  seenUidHead = (seenUidHead + 1) % SEEN_UID_MAX;
  if (seenUidCount < SEEN_UID_MAX) seenUidCount++;
}

// 写 CCCD 订阅 notify (CCCD = value_handle+1, ANCS 标准布局)
static void ancsSubscribe(uint16_t valHandle) {
  uint8_t v[2] = { 0x01, 0x00 };
  ble_gattc_write_flat(ancsConn, valHandle + 1, v, 2, NULL, NULL);
}

// 收到 Notification Source(8字节): 新增通知 → 向 Control Point 请求详情
static void ancsOnNotifSrc(const uint8_t *d, int len) {
  ancsActMs = millis();                        // 收到 NS 流量 = ANCS 通道活着(诊断/看门狗)
  if (len < 8) return;
  if (d[0] != 0) return;                       // EventID: 只处理 0=Added(新增)
  // NotificationUID(小端4字节) 去重: iOS 重连会把通知中心现存通知全以 Added+PreExisting 重推,
  // 同一条 UID 稳定。靠 UID 而非 PreExisting 标志区分——这样断链期间漏的(新UID)能补弹, 已弹过的不重弹。
  uint32_t uid = d[4] | ((uint32_t)d[5] << 8) | ((uint32_t)d[6] << 16) | ((uint32_t)d[7] << 24);
  if (uidSeen(uid)) return;                     // 已处理过, 跳过
  bool preExisting = d[1] & 0x04;               // EventFlags bit2: 连接建立前已存在于通知中心
  if (preExisting && ancsFirstSession) {        // 开机首连: 通知中心残留, 静默吸收不弹(避免重启刷屏)
    uidMark(uid);
    return;
  }
  uidMark(uid);                                 // 其余(实时新消息 / 断链期间漏掉的)正常弹
  uint8_t req[16]; int n = 0;
  req[n++] = 0x00;                             // CommandID = GetNotificationAttributes
  req[n++] = d[4]; req[n++] = d[5]; req[n++] = d[6]; req[n++] = d[7];   // NotificationUID
  req[n++] = 0x00;                             // AttributeID 0 = AppIdentifier
  req[n++] = 0x01; req[n++] = 0x40; req[n++] = 0x00;   // 1=Title  maxlen 64  (群聊发件人名可能较长)
  req[n++] = 0x03; req[n++] = 0x00; req[n++] = 0x04;   // 3=Message maxlen 1024 (~340 汉字, 长消息靠翻页滚动看)
  dsLen = 0;
  ble_gattc_write_flat(ancsConn, ancsCP_h, req, n, NULL, NULL);
}

// 等 GetAppAttributes 返回显示名期间, 暂存这条通知的内容
static String ancsPendApp, ancsPendTitle, ancsPendMsg;

// 发 GetAppAttributes 请求 App 显示名 (CommandID 1 + appId\0 + AttributeID 0)
static void ancsReqAppAttrs(const String &appId) {
  ancsAppAttrPending = true;                          // 真·取名请求, 区分看门狗探测应答
  uint8_t req[96]; int n = 0;
  req[n++] = 0x01;                                   // CommandID = GetAppAttributes
  for (int i = 0; i < (int)appId.length() && n < 92; i++) req[n++] = appId[i];
  req[n++] = 0x00;                                   // AppIdentifier 字符串结束
  req[n++] = 0x00;                                   // AttributeID 0 = Display Name
  dsLen = 0;
  ble_gattc_write_flat(ancsConn, ancsCP_h, req, n, NULL, NULL);
}

// 收到 Data Source: 按 CommandID 分支 (0=通知详情, 1=App显示名)
static void ancsOnDataSrc(const uint8_t *d, int len) {
  ancsActMs = millis();                          // 收到 DS 流量 = ANCS 通道活着(诊断/看门狗)
  if (dsLen + len > (int)sizeof(dsBuf)) dsLen = 0;
  memcpy(dsBuf + dsLen, d, len); dsLen += len;
  if (dsLen < 1) return;

  if (dsBuf[0] == 0) {                                // GetNotificationAttributes 响应
    String appId, title, msg; bool gotMsg = false;
    int p = 5;                                        // 跳过 CommandID(1)+UID(4)
    while (p + 3 <= dsLen) {
      uint8_t  aid  = dsBuf[p];
      uint16_t alen = dsBuf[p+1] | (dsBuf[p+2] << 8);
      if (p + 3 + alen > dsLen) return;               // 还没收全, 等下个 notify
      String val; for (int i = 0; i < alen; i++) val += (char)dsBuf[p+3+i];
      if      (aid == 0) appId = val;
      else if (aid == 1) title = val;
      else if (aid == 3) { msg = val; gotMsg = true; }
      p += 3 + alen;
    }
    if (gotMsg) {
      int fi = appFilterFind(appId);
      if (fi >= 0 && appFilters[fi].name.length() && appFilters[fi].name != appId) {
        notifInject(appId, appFilters[fi].name, title, msg);   // 已知友好名, 直接弹
        dsLen = 0;
      } else {                                        // 未知 App → 先取显示名再弹
        ancsPendApp = appId; ancsPendTitle = title; ancsPendMsg = msg;
        ancsReqAppAttrs(appId);
      }
    }
  } else if (dsBuf[0] == 1) {                         // GetAppAttributes 响应 → 显示名 / 存活探测应答
    if (ancsProbeOut && !ancsAppAttrPending) {        // 看门狗探测的应答: 通道活着, 清标志, 不弹通知
      ancsProbeOut = false; dsLen = 0;
      Serial.println("[ANCS] probe ack");
      return;
    }
    ancsAppAttrPending = false;
    int p = 1;
    while (p < dsLen && dsBuf[p] != 0) p++;           // 跳过 AppIdentifier 字符串
    p++;                                              // 跳过 \0
    String dn;
    if (p + 3 <= dsLen) {
      uint16_t alen = dsBuf[p+1] | (dsBuf[p+2] << 8);
      if (p + 3 + alen <= dsLen)
        for (int i = 0; i < alen; i++) dn += (char)dsBuf[p+3+i];
    }
    notifInject(ancsPendApp, dn.length() ? dn : ancsPendApp, ancsPendTitle, ancsPendMsg);
    dsLen = 0;
  }
}

// 全局 gap 事件监听 (NimBLEServer 不转发 NOTIFY_RX, 用 listener 收对端 notify)
static int ancsGapListener(struct ble_gap_event *event, void *arg) {
  if (event->type == BLE_GAP_EVENT_NOTIFY_RX) {
    uint16_t h   = event->notify_rx.attr_handle;
    int      len = OS_MBUF_PKTLEN(event->notify_rx.om);
    if (len > 380) len = 380;
    uint8_t buf[380];
    if (os_mbuf_copydata(event->notify_rx.om, 0, len, buf) == 0) {
      if      (h == ancsNS_h) ancsOnNotifSrc(buf, len);
      else if (h == ancsDS_h) ancsOnDataSrc(buf, len);
      else if (gattSvcChangedH && h == gattSvcChangedH) {   // iOS GATT 变化 → 请求重发现 ANCS
        Serial.println("[ANCS] Service Changed indication -> rescan ANCS");
        ancsRescanReq = true;                               // 主任务 blePoll 处理(不在 host task 里重发现)
      }
    }
  }
  return 0;
}

// 发现 ANCS 的 characteristic, 记 3 个 value handle, 完成后订阅
static int ancsChrDiscCb(uint16_t ch, const struct ble_gatt_error *err,
                         const struct ble_gatt_chr *chr, void *arg) {
  if (err->status == 0 && chr) {
    if      (ble_uuid_cmp(&chr->uuid.u, &ANCS_NS_UUID.u) == 0) ancsNS_h = chr->val_handle;
    else if (ble_uuid_cmp(&chr->uuid.u, &ANCS_CP_UUID.u) == 0) ancsCP_h = chr->val_handle;
    else if (ble_uuid_cmp(&chr->uuid.u, &ANCS_DS_UUID.u) == 0) ancsDS_h = chr->val_handle;
  } else {                                     // 发现结束 → 订阅 (先 DS 后 NS)
    if (ancsDS_h) ancsSubscribe(ancsDS_h);
    if (ancsNS_h) ancsSubscribe(ancsNS_h);
    bool ok = (ancsNS_h && ancsCP_h && ancsDS_h);
    strcpy((char *)ancsDbg, ok ? "ANCS已订阅, 待通知" : "ANCS特征缺失");
    // 订阅成功后延迟放松连接参数(留时间给首批属性拉取); 见 blePoll
    if (ok) {
      bleSubbed          = true;                  // 本会话已订上 → 解除建链看门狗(后续空闲不再误判)
      connRelaxAt        = millis() + 3000;
      ancsSubMs          = millis();
      ancsActMs          = millis();              // 订阅即视为一次活动, 探测从此刻起算
      ancsProbeOut       = false;
      ancsAppAttrPending = false;
      ancsNextProbe      = millis() + ANCS_PROBE_INTERVAL_MS;   // 看门狗存活探测起算
      gattScDiscAt       = millis() + 1500;     // 订阅完再发现 Service Changed(避免GATT proc叠放)
      Serial.printf("[ANCS] subscribed t=%lu\n", (unsigned long)millis());
    }
  }
  return 0;
}

static int ancsSvcDiscCb(uint16_t ch, const struct ble_gatt_error *err,
                         const struct ble_gatt_svc *svc, void *arg) {
  if (err->status == 0 && svc) {
    ancsSvcFound = true;
    ancsSvcStart = svc->start_handle;
    ancsSvcEnd   = svc->end_handle;
    strcpy((char *)ancsDbg, "ANCS找到, 发现特征");
  } else {
    if (ancsSvcFound) {                        // 找到 service → 发现其 characteristics
      ancsNS_h = ancsCP_h = ancsDS_h = 0;
      ble_gattc_disc_all_chrs(ancsConn, ancsSvcStart, ancsSvcEnd, ancsChrDiscCb, NULL);
    } else if (ancsRetries < 8) {              // 没找到 → 延迟重试
      ancsRetries++;
      ancsRetryAt = millis() + 2000;
      snprintf((char *)ancsDbg, sizeof(ancsDbg), "ANCS等待中 重试%d", ancsRetries);
    } else {
      strcpy((char *)ancsDbg, "ANCS未找到(已放弃)");
    }
  }
  return 0;
}
static void ancsStartDiscovery(uint16_t ch) {
  ancsConn     = ch;
  ancsSvcFound = false;
  ble_gattc_disc_svc_by_uuid(ch, &ANCS_SVC_UUID.u, ancsSvcDiscCb, NULL);
}

// ── 发现并订阅 GATT Generic Attribute(0x1801) 里的 Service Changed(0x2A05) ──
static const ble_uuid16_t GATT_GENATTR_UUID = BLE_UUID16_INIT(0x1801);
static const ble_uuid16_t GATT_SVCCHG_UUID  = BLE_UUID16_INIT(0x2A05);

static int gattScChrCb(uint16_t ch, const struct ble_gatt_error *err,
                       const struct ble_gatt_chr *chr, void *arg) {
  if (err->status == 0 && chr) {
    if (ble_uuid_cmp(&chr->uuid.u, &GATT_SVCCHG_UUID.u) == 0) gattSvcChangedH = chr->val_handle;
  } else if (gattSvcChangedH) {                 // 发现结束 → 订阅 indication (CCCD=val+1, {02,00})
    uint8_t v[2] = { 0x02, 0x00 };
    ble_gattc_write_flat(ancsConn, gattSvcChangedH + 1, v, 2, NULL, NULL);
    Serial.printf("[ANCS] Service Changed subscribed h=%u\n", (unsigned)gattSvcChangedH);
  }
  return 0;
}
static int gattScSvcCb(uint16_t ch, const struct ble_gatt_error *err,
                       const struct ble_gatt_svc *svc, void *arg) {
  if (err->status == 0 && svc) {
    gattScSvcStart = svc->start_handle;
    gattScSvcEnd   = svc->end_handle;
  } else if (gattScSvcStart) {                  // 找到 0x1801 → 发现其特征找 0x2A05
    gattSvcChangedH = 0;
    ble_gattc_disc_all_chrs(ancsConn, gattScSvcStart, gattScSvcEnd, gattScChrCb, NULL);
  }
  return 0;
}
static void gattDiscServiceChanged() {
  gattScSvcStart = 0;
  ble_gattc_disc_svc_by_uuid(ancsConn, &GATT_GENATTR_UUID.u, gattScSvcCb, NULL);
}

// ── BLE peripheral 回调 ──
class BleServerCb : public NimBLEServerCallbacks {
  void onConnect(NimBLEServer *s, ble_gap_conn_desc *desc) override {
    bleState  = BLE_CONNECTED;
    ancsConn   = desc->conn_handle;       // 立即记当前会话句柄(建链看门狗需要它来强制断开)
    ancsConnMs = millis();
    Serial.printf("[BLE] onConnect t=%lu\n", (unsigned long)ancsConnMs);
    // 连上即主动发起加密(无论本机有无 bond)——ANCS 配件的标准做法:
    //  - 双方 bond 匹配 → 用已存 LTK 秒加密;
    //  - 本机有 bond 但 iOS 已"忘记设备"(单边失配)→ iOS 转为发起全新配对 → 我方触发
    //    BLE_GAP_EVENT_REPEAT_PAIRING, 库只删这个失配对端旧 bond 并就地重配(NimBLEServer.cpp:510),
    //    几秒自愈, 无需手动清 bond。★绝不被动空等 iOS 加密(那正是之前"等iOS加密"死锁的根源)。
    strcpy((char *)ancsDbg, NimBLEDevice::getNumBonds() ? "已连接, 加密中..." : "已连接, 配对中...");
    NimBLEDevice::startSecurity(desc->conn_handle);
    bleUiDirty = true;                     // 回调在 BLE host task, 不能碰 LCD; 交主任务重画
  }
  void onDisconnect(NimBLEServer *s) override {
    Serial.println("[BLE] onDisconnect");
    ancsFirstSession = false;              // 首会话结束: 之后重连的 PreExisting 批当"断链期间漏掉"处理(靠UID补推)
    gattSvcChangedH  = 0;                  // Service Changed 句柄按会话重置, 重连后重发现
    gattScDiscAt     = 0;
    ancsRescanReq    = false;
    ancsNextProbe    = 0;                  // 看门狗解除武装(重订阅后再起算), 防发现期误触发
    ancsProbeOut     = false;
    ancsNS_h = ancsCP_h = ancsDS_h = 0;   // GATT句柄按会话失效, 重连后重发现重订阅(也修 stat 残留 sub=yes)
    bleSubbed        = false;             // 重置本会话订阅标志(建链看门狗重新起算)
    bleState = BLE_BONDED_DISC;            // 断开后视为已配对·未连
    NimBLEDevice::startAdvertising();      // 继续广播等待重连
    bleUiDirty = true;                     // 同上, 交主任务重画
  }
  void onAuthenticationComplete(ble_gap_conn_desc *desc) override {
    snprintf((char *)ancsDbg, sizeof(ancsDbg), "配对完成 enc=%d, 等ANCS",
             (int)desc->sec_state.encrypted);
    if (desc->sec_state.encrypted) {        // 延迟首次发现, 给 iOS 的 ANCS 就绪时间
      ancsConn    = desc->conn_handle;
      ancsRetries = 0;
      ancsRetryAt = millis() + 1500;
    }
  }
};

void bleStart() {
  if (bleServer) return;                   // 已启动
  ancsFirstSession = true;                 // 重新启用 BLE 视为新开机首连: 吸收通知中心残留不弹
  bleSubbed = false;                       // 建链看门狗状态归零
  seenUidCount = 0; seenUidHead = 0;
  setCpuFrequencyMhz(CPU_FREQ_HIGH);       // 关键: BLE 射频/协议栈需 80MHz, 10MHz 下 init 必触发 IWDT 死机
  NimBLEDevice::init("Cardputer");
  NimBLEDevice::setPower(ESP_PWR_LVL_P9);
  // Just Works 配对 + bonding (ANCS 需要加密链路)
  NimBLEDevice::setSecurityAuth(true, false, true);
  NimBLEDevice::setSecurityIOCap(BLE_HS_IO_NO_INPUT_OUTPUT);
  bleServer = NimBLEDevice::createServer();
  bleServer->setCallbacks(new BleServerCb());
  if (!ancsListenerReg) {   // 注册全局 gap 监听以接收 iOS 的 ANCS notify
    ble_gap_event_listener_register(&ancsListener, ancsGapListener, NULL);
    ancsListenerReg = true;
  }
  NimBLEAdvertising *adv = NimBLEDevice::getAdvertising();
  adv->setMinInterval(0x30);   // ~30ms 快广播, 重启后让 iOS 更快发现并自动重连
  adv->setMaxInterval(0x60);   // ~60ms
  // iOS 设置据"主包里有 ANCS solicitation"才把本机当可配对通知设备显示。
  // 31 字节限制: flags(3) + name(2+8) + solicitation(2+16) = 31, 故名字压到 8 字符。
  NimBLEAdvertisementData advData;
  advData.setFlags(0x06);
  advData.setName("Cardputr");
  // AD type 0x15 = 128-bit service solicitation; ANCS UUID 7905F431-... 小端字节序
  static const uint8_t ancsSol[18] = {
    0x11, 0x15,
    0xD0, 0x00, 0x2D, 0x12, 0x1E, 0x4B, 0x0F, 0xA4,
    0x99, 0x4E, 0xCE, 0xB5, 0x31, 0xF4, 0x05, 0x79
  };
  advData.addData(std::string((const char *)ancsSol, sizeof(ancsSol)));
  adv->setAdvertisementData(advData);
  {
    std::string p = advData.getPayload();
    Serial.print("[BLE] advPayload: ");
    for (size_t i = 0; i < p.size(); i++) Serial.printf("%02X ", (uint8_t)p[i]);
    Serial.printf("(%d B)\n", (int)p.size());
  }
  // 扫描响应放外观 (手环样)
  NimBLEAdvertisementData scanData;
  scanData.setAppearance(0x00C0);
  adv->setScanResponseData(scanData);

  bool advOk = adv->start();
  bleState = (NimBLEDevice::getNumBonds() > 0) ? BLE_BONDED_DISC : BLE_IDLE;
  Serial.printf("[BLE] bleStart: advOk=%d bonds=%d addr=%s\n",
                (int)advOk, (int)NimBLEDevice::getNumBonds(),
                NimBLEDevice::getAddress().toString().c_str());
}

void bleStop() {
  if (bleServer) {
    NimBLEDevice::deinit(true);
    bleServer = nullptr;
  }
  bleState = BLE_OFF;
}

// 看门狗存活探测: 向 Control Point 发 GetAppAttributes(必装App)。
// 应答走 DS dsBuf[0]==1 分支, 用 ancsProbeOut 标志识别为探测, 不弹通知。
static void ancsSendProbe() {
  static const char appid[] = ANCS_PROBE_APPID;
  uint8_t req[64]; int n = 0;
  req[n++] = 0x01;                                          // CommandID = GetAppAttributes
  for (int i = 0; appid[i] && n < 60; i++) req[n++] = appid[i];
  req[n++] = 0x00;                                          // AppIdentifier 结束
  req[n++] = 0x00;                                          // AttributeID 0 = Display Name
  dsLen = 0;
  ble_gattc_write_flat(ancsConn, ancsCP_h, req, n, NULL, NULL);
}

void blePoll() {
  // ANCS 发现的延迟/重试调度 (iOS GATT 表就绪需要时间)
  if (ancsRetryAt && (int32_t)(millis() - ancsRetryAt) >= 0) {
    ancsRetryAt = 0;
    if (bleState == BLE_CONNECTED) ancsStartDiscovery(ancsConn);
  }
  // 订阅完成后发现并订阅 Service Changed(官方双保险)
  if (gattScDiscAt && (int32_t)(millis() - gattScDiscAt) >= 0) {
    gattScDiscAt = 0;
    if (bleState == BLE_CONNECTED) gattDiscServiceChanged();
  }
  // 收到 Service Changed indication → 重发现 ANCS 重订阅(在主任务做, 不在 BLE host task)
  if (ancsRescanReq) {
    ancsRescanReq = false;
    if (bleState == BLE_CONNECTED) {
      ancsNS_h = ancsCP_h = ancsDS_h = 0;     // 清旧句柄, 暂停看门狗探测直到重订阅
      ancsRetries = 0;
      strcpy((char *)ancsDbg, "ANCS服务变更, 重发现");
      ancsStartDiscovery(ancsConn);
    }
  }
  // 订阅完成后放松连接参数省电: interval 30-60ms + slave latency 20
  // → 无消息时从机最长约 60ms×(20+1)=1.26s 才需醒(iOS 有通知会照常在连接事件推, 不影响及时性)。
  //   省的是射频/协议栈的唤醒频率(约降 40 倍); CPU 仍 80MHz(light sleep 受 core 限制用不了)。
  if (connRelaxAt && (int32_t)(millis() - connRelaxAt) >= 0) {
    connRelaxAt = 0;
    if (bleServer && bleState == BLE_CONNECTED)
      bleServer->updateConnParams(ancsConn, 24, 48, 20, 400);  // 单位: interval×1.25ms, timeout×10ms
  }

  // ── 建链/订阅 看门狗: CONNECTED 但迟迟没订上 ANCS → 死链/单边bond死锁, 强制重广播自愈 ──
  // ★只在 bleSubbed=false(本会话从未订阅成功)时计时, 所以:
  //   - 已订阅后空闲(无消息)的健康连接: bleSubbed=true → 永不触发, 不会每分钟重连;
  //   - Service Changed 重发现期: bleSubbed 仍为 true → 不误伤;
  //   - 覆盖: "等iOS加密"单边死锁 / 配对握手卡死 / ANCS发现失败 / 链路死了onDisconnect没触发的幽灵态。
  if (bleState == BLE_CONNECTED && !bleSubbed && ancsConnMs
      && (int32_t)(millis() - ancsConnMs) >= (int32_t)BLE_SETUP_TIMEOUT_MS) {
    Serial.printf("[BLE] setup timeout (%lus, no ANCS) -> disconnect & re-advertise\n",
                  (unsigned long)((millis() - ancsConnMs) / 1000));
    strcpy((char *)ancsDbg, "建链超时, 重连中");
    ancsConnMs = 0;                         // 防本次重复触发(下次 onConnect 重置)
    if (bleServer) bleServer->disconnect(ancsConn);   // 断开→重广播→iOS重连重走加密(单边失配走REPEAT_PAIRING自愈)
  }

  // ── ANCS 存活看门狗 (仅在订阅完成后运行) ──
  // 应对"链路还连着但通知彻底不推"的 ANCS 会话失效(苹果规范已述, 见文件头注释)。
  // 必须 ancsNextProbe!=0(订阅完成才置)做闸: 否则发现期句柄已就位但探测计划还是0会误触发。
  if (bleState == BLE_CONNECTED && ancsNextProbe && ancsNS_h && ancsCP_h && ancsDS_h) {
    uint32_t now = millis();
    if (ancsProbeOut) {                                       // 有探测在飞: 等应答或判超时
      if ((int32_t)(now - ancsProbeMs) >= (int32_t)ANCS_PROBE_TIMEOUT_MS) {
        ancsProbeOut  = false;
        ancsNextProbe = now + ANCS_PROBE_INTERVAL_MS;
        strcpy((char *)ancsDbg, "ANCS探测超时, 重连中");
        Serial.println("[ANCS] probe TIMEOUT -> force reconnect");
        if (bleServer) bleServer->disconnect(ancsConn);       // 断开→重广播→iOS重连→重发现重订阅(新会话)
      }
    } else if ((int32_t)(now - ancsNextProbe) >= 0 && dsLen == 0 && !ancsAppAttrPending) {
      ancsProbeOut  = true;                                   // 通道空闲且到点: 发探测
      ancsProbeMs   = now;
      ancsNextProbe = now + ANCS_PROBE_INTERVAL_MS;
      Serial.printf("[ANCS] liveness probe t=%lu (idle %lus)\n",
                    (unsigned long)now, (unsigned long)((now - ancsActMs) / 1000));
      ancsSendProbe();
    }
    // 通知页底部心跳: 已订阅空闲时显示存活 + 上条通知龄, 便于一眼看出"连着但不推"
    if (!ancsProbeOut) {
      if (ancsNotifMs)
        snprintf((char *)ancsDbg, sizeof(ancsDbg), "ANCS活跃 上条%lum前",
                 (unsigned long)((now - ancsNotifMs) / 60000UL));
      else
        strcpy((char *)ancsDbg, "ANCS活跃 待首条通知");
    }
  }
}

// 顶栏 BLE/未读 状态图标 (画在信号格右侧, x≈30)。功能关则不画。
void drawBleIcon(int x, int y, uint16_t bg) {
  if (!bleEnabled) return;
  int unread = notifUnread();
  if (unread > 0) {
    // 信封 + 未读数
    uint16_t c = TFT_YELLOW;
    canvas.drawRect(x, y + 1, 13, 9, c);
    canvas.drawLine(x,      y + 1, x + 6,  y + 6, c);
    canvas.drawLine(x + 12, y + 1, x + 6,  y + 6, c);
    char num[6]; snprintf(num, sizeof(num), "%d", unread);
    canvas.setTextSize(1);
    canvas.setTextColor(TFT_WHITE, bg);
    canvas.setCursor(x + 16, y + 1);
    canvas.print(num);
    return;
  }
  uint16_t blue = (uint16_t)0x055F;
  if (bleState == BLE_CONNECTED) {
    // 已连接: 双环 (相交两圆)
    canvas.drawCircle(x + 3, y + 6, 3, blue);
    canvas.drawCircle(x + 8, y + 6, 3, blue);
    return;
  }
  // 蓝牙符号 (IDLE=开未配对 / BONDED_DISC=配对未连)
  int cx = x + 3;
  canvas.drawLine(cx, y + 1, cx,     y + 11, blue);
  canvas.drawLine(cx, y + 1, cx + 3, y + 3,  blue);
  canvas.drawLine(cx + 3, y + 3, cx - 3, y + 9, blue);
  canvas.drawLine(cx, y + 11, cx + 3, y + 9, blue);
  canvas.drawLine(cx + 3, y + 9, cx - 3, y + 3, blue);
  if (bleState == BLE_BONDED_DISC) {
    // 配对但未连接: 红叉
    canvas.drawLine(x - 1, y + 1, x + 7, y + 11, TFT_RED);
    canvas.drawLine(x + 7, y + 1, x - 1, y + 11, TFT_RED);
  }
}
