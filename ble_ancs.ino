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
static uint8_t  dsBuf[400];                  // Data Source 响应累积 (大消息跨多个 notify)
static int      dsLen = 0;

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
  req[n++] = 0x01; req[n++] = 0x20; req[n++] = 0x00;   // 1=Title  maxlen 32
  req[n++] = 0x03; req[n++] = 0x40; req[n++] = 0x00;   // 3=Message maxlen 64
  dsLen = 0;
  ble_gattc_write_flat(ancsConn, ancsCP_h, req, n, NULL, NULL);
}

// 等 GetAppAttributes 返回显示名期间, 暂存这条通知的内容
static String ancsPendApp, ancsPendTitle, ancsPendMsg;

// 发 GetAppAttributes 请求 App 显示名 (CommandID 1 + appId\0 + AttributeID 0)
static void ancsReqAppAttrs(const String &appId) {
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
  } else if (dsBuf[0] == 1) {                         // GetAppAttributes 响应 → 显示名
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
    strcpy((char *)ancsDbg,
           (ancsNS_h && ancsCP_h && ancsDS_h) ? "ANCS已订阅, 待通知" : "ANCS特征缺失");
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

// ── BLE peripheral 回调 ──
class BleServerCb : public NimBLEServerCallbacks {
  void onConnect(NimBLEServer *s, ble_gap_conn_desc *desc) override {
    bleState = BLE_CONNECTED;
    if (NimBLEDevice::getNumBonds() == 0) {           // 仅首次(未配对)主动发起配对
      strcpy((char *)ancsDbg, "已连接, 配对中...");
      NimBLEDevice::startSecurity(desc->conn_handle);
    } else {
      strcpy((char *)ancsDbg, "已连接(等iOS加密)");    // 重连: iOS 用已存 bond 自动加密
    }
    bleUiDirty = true;                     // 回调在 BLE host task, 不能碰 LCD; 交主任务重画
  }
  void onDisconnect(NimBLEServer *s) override {
    Serial.println("[BLE] onDisconnect");
    ancsFirstSession = false;              // 首会话结束: 之后重连的 PreExisting 批当"断链期间漏掉"处理(靠UID补推)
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

void blePoll() {
  // ANCS 发现的延迟/重试调度 (iOS GATT 表就绪需要时间)
  if (ancsRetryAt && (int32_t)(millis() - ancsRetryAt) >= 0) {
    ancsRetryAt = 0;
    if (bleState == BLE_CONNECTED) ancsStartDiscovery(ancsConn);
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
