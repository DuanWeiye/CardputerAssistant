// ==========================================================================
// notify.ino — 通知页 / App 过滤 / 弹窗 / 消息浏览
// (与 Cardputer_CatM.ino 同目录, Arduino 自动拼接为同一编译单元)
// ==========================================================================

// =============================================================================
// App 过滤列表 + 通知页 / 弹窗 / 消息浏览 — 绘制 + 逻辑
// =============================================================================
// App 过滤列表序列化到 NVS (每行 "enabled\tid\tname")
void saveAppFilters() {
  String s;
  for (int i = 0; i < appFilterCount; i++) {
    s += appFilters[i].enabled ? '1' : '0';
    s += '\t'; s += appFilters[i].id;
    s += '\t'; s += appFilters[i].name;
    s += '\n';
  }
  prefs.putString(PREF_APP_FILTERS, s);
}


void loadAppFilters() {
  appFilterCount = 0;
  String s = prefs.getString(PREF_APP_FILTERS, "");
  int pos = 0;
  while (pos < (int)s.length() && appFilterCount < APP_FILTER_MAX) {
    int nl = s.indexOf('\n', pos);
    if (nl < 0) break;
    String line = s.substring(pos, nl); pos = nl + 1;
    int t1 = line.indexOf('\t');
    int t2 = (t1 >= 0) ? line.indexOf('\t', t1 + 1) : -1;
    if (t1 < 0 || t2 < 0) continue;
    appFilters[appFilterCount].enabled = (line[0] == '1');
    appFilters[appFilterCount].id      = line.substring(t1 + 1, t2);
    appFilters[appFilterCount].name    = line.substring(t2 + 1);
    appFilterCount++;
  }
}


int appFilterFind(const String &id) {
  for (int i = 0; i < appFilterCount; i++) if (appFilters[i].id == id) return i;
  return -1;
}


// 确保 app 在过滤表 (首次见到则新增, 默认开)。返回索引, 满则 -1。
int appFilterEnsure(const String &id, const String &name) {
  int i = appFilterFind(id);
  if (i >= 0) {
    if (name.length() && appFilters[i].name != name) { appFilters[i].name = name; saveAppFilters(); }
    return i;
  }
  if (appFilterCount >= APP_FILTER_MAX) return -1;
  appFilters[appFilterCount].id      = id;
  appFilters[appFilterCount].name    = name.length() ? name : id;
  appFilters[appFilterCount].enabled = true;
  saveAppFilters();
  return appFilterCount++;
}


// 从过滤表删除一个 App (idx 为 appFilters 下标), 后续条目前移, 持久化
void appFilterRemove(int idx) {
  if (idx < 0 || idx >= appFilterCount) return;
  for (int i = idx + 1; i < appFilterCount; i++) appFilters[i - 1] = appFilters[i];
  appFilterCount--;
  saveAppFilters();
}


void drawNotifContent() {
  canvas.setTextSize(1);
  canvas.setTextWrap(false);
  const int ROW_H = 18, TOP = 30, VIS = 5;   // 行高调大, 文字不挤
  const int N = 1 + appFilterCount;          // 0=总开关, 1.. = app

  if (notifSel < notifScroll)        notifScroll = notifSel;
  if (notifSel >= notifScroll + VIS) notifScroll = notifSel - VIS + 1;

  for (int row = 0; row < VIS; row++) {
    int idx = notifScroll + row;
    if (idx >= N) break;
    int y = TOP + row * ROW_H;
    bool sel = (idx == notifSel);
    uint16_t bg = sel ? TFT_WHITE : (uint16_t)0x0000;
    uint16_t fg = sel ? TFT_BLACK : TFT_WHITE;
    canvas.fillRect(0, y, DISP_W, ROW_H - 1, bg);
    canvas.setFont(&lgfx::fonts::efontCN_16);
    canvas.setTextColor(fg, bg);
    canvas.setCursor(4, y + 2);
    if (idx == 0) {
      const char *st = !bleEnabled ? "" :
                       (bleState == BLE_CONNECTED)   ? "已连接" :
                       (bleState == BLE_BONDED_DISC) ? "已配对·未连" : "未配对";
      char buf[48];
      snprintf(buf, sizeof(buf), "蓝牙通知: %s   %s", bleEnabled ? "开" : "关", st);
      canvas.print(buf);
    } else {
      int a = idx - 1;
      canvas.print(appFilters[a].enabled ? "[v] " : "[ ] ");
      canvas.print(appFilters[a].name);
    }
  }
  if (appFilterCount == 0) {
    canvas.setFont(&lgfx::fonts::efontCN_12);
    canvas.setTextColor(TFT_DARKGREY, TFT_BLACK);
    canvas.setCursor(4, TOP + ROW_H + 6);
    canvas.print("暂无 App, 收到通知后自动出现");
  }
  // 底部 BLE/ANCS 调试状态行 (实时反映连接/配对/ANCS发现)
  if (bleEnabled) {
    canvas.setFont(&lgfx::fonts::efontCN_12);
    canvas.setTextColor(TFT_CYAN, TFT_BLACK);
    canvas.setCursor(2, 122);
    canvas.print((const char *)ancsDbg);
  }
  canvas.setFont(&fonts::Font0);
}


void drawNotifPopup() {
  canvas.fillSprite(TFT_BLACK);
  canvas.setTextSize(1);
  canvas.setTextWrap(true);
  // 顶部 App 名条
  canvas.fillRect(0, 0, DISP_W, 18, (uint16_t)0x001F);
  canvas.setFont(&lgfx::fonts::efontCN_16);
  canvas.setTextColor(TFT_WHITE, (uint16_t)0x001F);
  canvas.setCursor(4, 1);
  canvas.print(lastNotif.app);
  // 标题
  canvas.setTextColor(TFT_YELLOW, TFT_BLACK);
  canvas.setCursor(4, 24);
  canvas.print(lastNotif.title);
  // 正文
  canvas.setTextColor(TFT_WHITE, TFT_BLACK);
  canvas.setCursor(4, 50);
  canvas.print(lastNotif.msg);
  canvas.setFont(&fonts::Font0);
  canvas.pushSprite(0, 0);
}


void drawNotifBrowse() {
  canvas.fillSprite(TFT_BLACK);
  canvas.setTextSize(1);
  canvas.setTextWrap(false);
  // 顶栏: 序号 + 退出提示
  canvas.fillRect(0, 0, DISP_W, 14, (uint16_t)0x0008);
  canvas.setFont(&lgfx::fonts::efontCN_12);
  canvas.setTextColor(TFT_CYAN, (uint16_t)0x0008);
  canvas.setCursor(3, 1);
  char nav[24];
  snprintf(nav, sizeof(nav), "消息 %d/%d", notifQCount ? notifBrowseIdx + 1 : 0, notifQCount);
  canvas.print(nav);
  canvas.setTextColor(TFT_DARKGREY, (uint16_t)0x0008);
  const char *hint = "ESC 退出";
  canvas.setCursor(DISP_W - canvas.textWidth(hint) - 3, 1);
  canvas.print(hint);

  if (notifQCount == 0) {
    canvas.setFont(&lgfx::fonts::efontCN_16);
    canvas.setTextColor(TFT_DARKGREY, TFT_BLACK);
    canvas.setCursor(4, 54);
    canvas.print("没有留存消息");
    canvas.setFont(&fonts::Font0);
    canvas.pushSprite(0, 0);
    return;
  }
  NotifItem &e = notifQueue[notifBrowseIdx];
  canvas.setFont(&lgfx::fonts::efontCN_16);
  canvas.setTextWrap(true);
  canvas.setTextColor(TFT_CYAN, TFT_BLACK);
  canvas.setCursor(4, 18);
  canvas.print(e.app);
  canvas.setTextColor(TFT_YELLOW, TFT_BLACK);
  canvas.setCursor(4, 40);
  canvas.print(e.title);
  canvas.setTextColor(TFT_WHITE, TFT_BLACK);
  canvas.setCursor(4, 66);
  canvas.print(e.msg);
  canvas.setFont(&fonts::Font0);
  canvas.pushSprite(0, 0);
}


// 入队 + 按 App 过滤 + 亮屏弹窗 (阶段1由模拟键调用, 阶段2由 ANCS 回调调用)
void notifInject(const String &appId, const String &appName, const String &title, const String &msg) {
  int fi = appFilterEnsure(appId, appName);            // 新 app 自动登记(默认开)
  if (fi >= 0 && !appFilters[fi].enabled) return;      // 该 app 已关, 忽略
  String shownApp = (fi >= 0) ? appFilters[fi].name
                              : (appName.length() ? appName : appId);

  if (notifQCount >= NOTIF_QUEUE_MAX) {        // 满: 丢最旧
    for (int i = 1; i < NOTIF_QUEUE_MAX; i++) notifQueue[i - 1] = notifQueue[i];
    notifQCount = NOTIF_QUEUE_MAX - 1;
  }
  NotifItem &e = notifQueue[notifQCount++];
  e.app = shownApp; e.title = title; e.msg = msg; e.seen = false;

  lastNotif    = e;
  notifPending = true;   // 主任务 loop 负责亮屏/弹窗 (notifInject 可能在 BLE host task 调, 不能碰 LCD)
}


// 退出消息浏览: 移除所有已看过(seen)的条目, 未读保留
void notifBrowseExit() {
  int w = 0;
  for (int i = 0; i < notifQCount; i++)
    if (!notifQueue[i].seen) notifQueue[w++] = notifQueue[i];
  notifQCount     = w;
  notifBrowse     = false;
  notifBrowseIdx  = 0;
}


