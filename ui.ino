// ==========================================================================
// ui.ino — 界面绘制 / 页面切换 / 设置 / 电源
// (与 Cardputer_CatM.ino 同目录, Arduino 自动拼接为同一编译单元)
// ==========================================================================

// 顶栏 BLE/未读 状态图标 (画在信号格右侧, x≈30)。功能关则不画。
void drawTopRow() {
  const uint16_t BG = 0x0008;
  canvas.fillRect(0, 0, DISP_W, 14, BG);

  uint16_t sigColor;
  if      (sigLevel >= 4) sigColor = TFT_GREEN;
  else if (sigLevel >= 2) sigColor = TFT_YELLOW;
  else if (sigLevel >= 1) sigColor = TFT_RED;
  else                    sigColor = TFT_DARKGREY;

  if (dtuParked) {
    // 蜂窝驻车(射频关)→ 5 根等高蓝色短条(满格 1/5 高, 底对齐), 形似省略号,
    // 与信号格同位同宽, 区分"休眠"与"没信号"。
    const uint16_t parkBlue = 0x055F;     // 与 BLE 图标同色系蓝
    for (int i = 0; i < 5; i++) {
      int x = 3 + i * 5;
      canvas.fillRect(x, 10, 4, 2, parkBlue);   // h=2 (满格 11 的约 1/5), 底边 y=12
    }
  } else {
    for (int i = 0; i < 5; i++) {
      int h = 3 + i * 2;
      int x = 3 + i * 5;
      int y = 12 - h;
      uint16_t c = (i < sigLevel) ? sigColor : (uint16_t)0x2104;
      canvas.fillRect(x, y, 4, h, c);
    }
  }

  // 进入设置或OTA时始终显示时间; 仅在停留于时间内容页(page0且未进设置/OTA)时隐藏
  if (ntpMillisAt != 0 && !(currentPage == 0 && !inSettings && !otaRunning)) {
    uint32_t elapsed = (millis() - ntpMillisAt) / 1000;
    uint32_t tod     = (ntpBaseSecs + elapsed) % 86400;
    char tBuf[6];
    snprintf(tBuf, sizeof(tBuf), "%02u:%02u", tod / 3600, (tod / 60) % 60);
    canvas.setTextColor(TFT_WHITE, BG);
    canvas.setTextSize(1);
    canvas.setCursor((DISP_W - canvas.textWidth(tBuf)) / 2, 3);
    canvas.print(tBuf);
  }

  // 5格电量图标（右对齐，每格5px宽8px高，1px间距）
  {
    int batBars = (batV > 0.5f)
      ? (batPct >= 90 ? 5 : batPct >= 70 ? 4 : batPct >= 50 ? 3 : batPct >= 30 ? 2 : batPct >= 10 ? 1 : 0)
      : 0;
    uint16_t batColor = (batPct > 50) ? (uint16_t)TFT_GREEN
                      : (batPct > 20) ? (uint16_t)TFT_YELLOW
                      :                 (uint16_t)TFT_RED;
    int bx0 = DISP_W - 3 - 29;  // 5*5 + 4*1 = 29px total
    for (int i = 0; i < 5; i++) {
      uint16_t c = (i < batBars) ? batColor : (uint16_t)0x2104;
      canvas.fillRect(bx0 + i * 6, 3, 5, 8, c);
    }
  }

  drawBleIcon(30, 1, BG);
}


void drawMain() {
  if (!screenOn) return;

  if (otaRunning) { drawOtaProgress(); return; }
  if (notifShowing) { drawNotifPopup(); return; }
  if (notifBrowse)  { drawNotifBrowse(); return; }

  canvas.fillSprite(TFT_BLACK);
  canvas.setTextSize(1);
  canvas.setTextWrap(false);

  drawTopRow();

  // ── 状态行 (y=14-27) ──
  const uint16_t SB = 0x1082;
  canvas.fillRect(0, 14, DISP_W, 14, SB);

  canvas.setTextColor(TFT_GREEN, SB);
  String cn = carrierName.isEmpty() ? "---" : carrierName;
  if ((int)cn.length() > 6) cn = cn.substring(0, 6);
  canvas.setCursor(3, 17);
  canvas.print(cn);

  canvas.setTextColor(TFT_YELLOW, SB);
  if (showLog) {
    uint32_t s = millis() / 1000;
    char utStr[22];
    snprintf(utStr, sizeof(utStr), "UP: %ud %uh %um",
             s / 86400, (s / 3600) % 24, (s / 60) % 60);
    canvas.setCursor((DISP_W - canvas.textWidth(utStr)) / 2, 17);
    canvas.print(utStr);
  } else {
    const char *title = (currentPage == 0) ? "Main"
                      : (currentPage == 1) ? "Claude Usage"
                      : (currentPage == 2) ? "DGX Status"
                      : (currentPage == 3) ? "Home Status"
                      : (currentPage == 4) ? "dB Meter"
                      : (currentPage == 5) ? "Chat"
                      : (currentPage == 6) ? "Power"
                      : "Notify";
    canvas.setCursor((DISP_W - canvas.textWidth(title)) / 2, 17);
    canvas.print(title);
  }

  if (batV > 0.5f) {
    char vStr[10];
    snprintf(vStr, sizeof(vStr), "%.2fV", batV);
    canvas.setTextColor(TFT_WHITE, SB);
    canvas.setCursor(DISP_W - canvas.textWidth(vStr) - 3, 17);
    canvas.print(vStr);
  }

  // ── 分隔线 ──
  canvas.drawLine(0, 28, DISP_W, 28, TFT_DARKGREY);

  // ── 内容区 (y=29-134) ──
  if (showLog) {
    canvas.setTextColor(TFT_WHITE, TFT_BLACK);
    canvas.setTextWrap(true);
    canvas.setCursor(0, 31);
    const int MAX_LINES = 13;
    String vis = consoleLog;
    int found = 0, pos = (int)vis.length();
    while (pos > 0) {
      pos--;
      if (vis[pos] == '\n') {
        found++;
        if (found >= MAX_LINES) { vis = vis.substring(pos + 1); break; }
      }
    }
    canvas.print(vis);
    canvas.setTextWrap(false);
  } else if (currentPage == 0) {
    drawTimeContent();
  } else if (currentPage == 1) {
    drawClaudeContent();
  } else if (currentPage == 2) {
    drawDgxContent();
  } else if (currentPage == 3) {
    drawHomeContent();
  } else if (currentPage == 4) {
    drawDbContent();
  } else if (currentPage == 5) {
    drawChatContent();
  } else if (currentPage == 6) {
    drawPowerContent();
  } else if (currentPage == 7) {
    drawNotifContent();
  }

  canvas.pushSprite(0, 0);
}


// =============================================================================
// drawClaudeContent — 内容区 y=29..134
// 三节均匀分布: barY=42/70/98, lastUpdate=124
// =============================================================================
void drawClaudeContent() {
  canvas.setTextSize(1);
  canvas.setTextWrap(false);

  if (!claudeData.valid) {
    canvas.setFont(&lgfx::fonts::efontCN_16);
    canvas.setTextColor(TFT_DARKGREY, TFT_BLACK);
    int tw = canvas.textWidth("等待数据...");
    canvas.setCursor((DISP_W - tw) / 2, 72);
    canvas.print("等待数据...");
    canvas.setFont(&fonts::Font0);
    return;
  }

  const int PAD_X = 8;
  const int bx    = PAD_X + 22;   // 4px gap between label and bar
  const int bw    = DISP_W - bx - PAD_X;
  const int bh    = 9;

  auto drawSection = [&](int barY, const char *label, float usedPct,
                         const char *info, uint16_t barColor) {
    canvas.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
    canvas.setCursor(PAD_X, barY);
    canvas.print(label);

    canvas.drawRect(bx, barY + 1, bw, bh, (uint16_t)0x4208);
    int fill = (int)((bw - 2) * constrain(usedPct, 0.0f, 100.0f) / 100.0f);
    if (fill > 0) canvas.fillRect(bx + 1, barY + 2, fill, bh - 2, barColor);

    canvas.setTextColor(TFT_WHITE, TFT_BLACK);
    int tw = canvas.textWidth(info);
    canvas.setCursor((DISP_W - tw) / 2, barY + bh + 3);
    canvas.print(info);
  };

  char tmp[48];

  // 5hr — barY=42
  {
    float availPct = claudeData.fiveHrPct;
    float usedPct  = 100.0f - availPct;
    String rt = claudeData.fiveHrReset;
    if (rt.length() >= 16) {
      rt = rt.substring(5, 16);
      snprintf(tmp, sizeof(tmp), "%.0f%% avail | until %s", availPct, rt.c_str());
    } else {
      snprintf(tmp, sizeof(tmp), "%.0f%% avail", availPct);
    }
    uint16_t c = (usedPct < 50) ? TFT_GREEN : (usedPct < 80) ? TFT_YELLOW : TFT_RED;
    drawSection(42, " 5h", usedPct, tmp, c);
  }

  // 7day — barY=70
  {
    float availPct = claudeData.sevenDayPct;
    float usedPct  = 100.0f - availPct;
    String rt = claudeData.sevenDayReset;
    if (rt.length() >= 16) rt = rt.substring(5, 16);
    snprintf(tmp, sizeof(tmp), "%.0f%% avail | until %s", availPct, rt.c_str());
    uint16_t c = (usedPct < 50) ? TFT_GREEN : (usedPct < 80) ? TFT_YELLOW : TFT_RED;
    drawSection(70, " 7d", usedPct, tmp, c);
  }

  // Extra — barY=98
  {
    float total   = claudeData.extraUsed + claudeData.extraRemain;
    float usedPct = (total > 0.0f) ? (claudeData.extraUsed / total * 100.0f) : 0.0f;
    snprintf(tmp, sizeof(tmp), "$%.2f used / $%.2f left",
             claudeData.extraUsed, claudeData.extraRemain);
    uint16_t c = (usedPct < 50) ? TFT_GREEN : (usedPct < 80) ? TFT_YELLOW : TFT_RED;
    drawSection(98, " Ex", usedPct, tmp, c);
  }

  // Last update — y=124
  {
    uint32_t minAgo = (millis() - claudeUpdatedMillis) / 60000UL;
    char upd[24];
    snprintf(upd, sizeof(upd), "Last update: %um", (unsigned)minAgo);
    canvas.setTextColor(claudeFetchFailed ? TFT_RED : (uint16_t)TFT_DARKGREY, TFT_BLACK);
    canvas.setCursor((DISP_W - canvas.textWidth(upd)) / 2, 124);
    canvas.print(upd);
  }
}


// =============================================================================
// drawDgxContent — 与 Claude 页相同布局: MEM/TMP/PWR + Last update
// barY=42/70/98, lastUpdate=124
// =============================================================================
void drawDgxContent() {
  canvas.setTextSize(1);
  canvas.setTextWrap(false);

  if (!dgxData.valid) {
    canvas.setFont(&lgfx::fonts::efontCN_16);
    canvas.setTextColor(TFT_DARKGREY, TFT_BLACK);
    int tw = canvas.textWidth("等待数据...");
    canvas.setCursor((DISP_W - tw) / 2, 72);
    canvas.print("等待数据...");
    canvas.setFont(&fonts::Font0);
    return;
  }

  const int PAD_X = 8;
  const int bx    = PAD_X + 22;   // 4px gap between label and bar
  const int bw    = DISP_W - bx - PAD_X;
  const int bh    = 9;

  auto drawSection = [&](int barY, const char *label, float usedPct,
                         const char *info, uint16_t barColor) {
    canvas.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
    canvas.setCursor(PAD_X, barY);
    canvas.print(label);

    canvas.drawRect(bx, barY + 1, bw, bh, (uint16_t)0x4208);
    int fill = (int)((bw - 2) * constrain(usedPct, 0.0f, 100.0f) / 100.0f);
    if (fill > 0) canvas.fillRect(bx + 1, barY + 2, fill, bh - 2, barColor);

    canvas.setTextColor(TFT_WHITE, TFT_BLACK);
    int tw = canvas.textWidth(info);
    canvas.setCursor((DISP_W - tw) / 2, barY + bh + 3);
    canvas.print(info);
  };

  char tmp[32];

  // Memory — barY=42
  {
    float pct = (float)dgxData.memPct;
    snprintf(tmp, sizeof(tmp), "%dG used", dgxData.memGb);
    uint16_t c = (pct < 50) ? TFT_GREEN : (pct < 80) ? TFT_YELLOW : TFT_RED;
    drawSection(42, "MEM", pct, tmp, c);
  }

  // Temperature — barY=70 (20-100°C range)
  {
    float pct = constrain((float)(dgxData.tempC - 20) / 80.0f * 100.0f, 0.0f, 100.0f);
    snprintf(tmp, sizeof(tmp), "%d C", dgxData.tempC);
    uint16_t c = (pct < 50) ? TFT_GREEN : (pct < 75) ? TFT_YELLOW : TFT_RED;
    drawSection(70, "TMP", pct, tmp, c);
  }

  // Power — barY=98 (0-100W range for DGX Spark GB10)
  {
    float pct = constrain((float)dgxData.powerW, 0.0f, 100.0f);
    snprintf(tmp, sizeof(tmp), "%d W", dgxData.powerW);
    uint16_t c = (pct < 50) ? TFT_GREEN : (pct < 80) ? TFT_YELLOW : TFT_RED;
    drawSection(98, "PWR", pct, tmp, c);
  }

  // Last update — y=124
  {
    uint32_t minAgo = (millis() - dgxUpdatedMillis) / 60000UL;
    char upd[24];
    snprintf(upd, sizeof(upd), "Last update: %um", (unsigned)minAgo);
    canvas.setTextColor(dgxFetchFailed ? TFT_RED : (uint16_t)TFT_DARKGREY, TFT_BLACK);
    canvas.setCursor((DISP_W - canvas.textWidth(upd)) / 2, 124);
    canvas.print(upd);
  }
}


// =============================================================================
// drawHomeContent — 简单文字显示: 温度 + 湿度
// =============================================================================
void drawHomeContent() {
  canvas.setTextSize(1);
  canvas.setTextWrap(false);

  if (!homeData.valid) {
    canvas.setFont(&lgfx::fonts::efontCN_16);
    canvas.setTextColor(TFT_DARKGREY, TFT_BLACK);
    int tw = canvas.textWidth("等待数据...");
    canvas.setCursor((DISP_W - tw) / 2, 72);
    canvas.print("等待数据...");
    canvas.setFont(&fonts::Font0);
    return;
  }

  char line1[32], line2[32];
  snprintf(line1, sizeof(line1), "温度: %.1f°C", homeData.temp);
  snprintf(line2, sizeof(line2), "湿度: %.1f%%", homeData.hum);

  canvas.setFont(&lgfx::fonts::efontCN_16);
  canvas.setTextColor(TFT_WHITE, TFT_BLACK);
  canvas.setCursor((DISP_W - canvas.textWidth(line1)) / 2, 50);
  canvas.print(line1);
  canvas.setCursor((DISP_W - canvas.textWidth(line2)) / 2, 72);
  canvas.print(line2);
  canvas.setFont(&fonts::Font0);

  // Last update — y=124
  {
    uint32_t minAgo = (millis() - homeUpdatedMillis) / 60000UL;
    char upd[24];
    snprintf(upd, sizeof(upd), "Last update: %um", (unsigned)minAgo);
    canvas.setTextColor(homeFetchFailed ? TFT_RED : (uint16_t)TFT_DARKGREY, TFT_BLACK);
    canvas.setCursor((DISP_W - canvas.textWidth(upd)) / 2, 124);
    canvas.print(upd);
  }
}


// =============================================================================
// drawSettings
// =============================================================================
void drawSettings() {
  canvas.fillSprite(TFT_BLACK);
  canvas.setTextSize(1);
  canvas.setTextWrap(false);

  drawStdHeader("设置");

  // 选项行 (每项 20px, 可滚动)
  const int VIS = 5;
  if (settingsSel < settingsScroll)        settingsScroll = settingsSel;
  if (settingsSel >= settingsScroll + VIS) settingsScroll = settingsSel - VIS + 1;

  for (int row = 0; row < VIS; row++) {
    int i = settingsScroll + row;
    if (i >= SETTINGS_COUNT) break;
    int      y  = 32 + row * 20;
    uint16_t bg = (i == settingsSel) ? TFT_WHITE : (uint16_t)0x2104;
    uint16_t fg = (i == settingsSel) ? TFT_BLACK : TFT_WHITE;
    canvas.fillRect(0, y, DISP_W, 18, bg);
    canvas.setTextColor(fg, bg);
    char buf[40];
    switch (i) {
      case 0: snprintf(buf, sizeof(buf), "刷新: %d分钟",   fetchIntervalMin);  break;
      case 1: snprintf(buf, sizeof(buf), "休眠: %d秒",     screenOffSec);      break;
      case 2: snprintf(buf, sizeof(buf), "通知亮屏: %d秒", notifWakeSec);      break;
      case 3: snprintf(buf, sizeof(buf), "亮度: %d",       displayBrightness); break;
      case 4: snprintf(buf, sizeof(buf), "AT透传");                            break;
      case 5: snprintf(buf, sizeof(buf), "固件更新 v" FIRMWARE_VERSION);      break;
    }
    canvas.setFont(&lgfx::fonts::efontCN_16);
    canvas.setCursor(4, y + 2);
    canvas.print(buf);
    canvas.setFont(&fonts::Font0);
  }

  canvas.pushSprite(0, 0);
}


// =============================================================================
// switchPage — 切换到目标页; 若数据过期则触发立即刷新
// =============================================================================
void switchPage(int newPage) {
  pwrlogClearArmed = false;   // 离开/切换页面时取消 Power 页清空待确认
  if (newPage == currentPage) { drawMain(); return; }
  if (currentPage == 4) stopListening();
  if (currentPage == 5) chatInputMode = false;
  currentPage = newPage;

  if (newPage >= 1 && newPage <= 3) {
    uint32_t lastUpd = (newPage == 1) ? claudeUpdatedMillis
                     : (newPage == 2) ? dgxUpdatedMillis
                     : homeUpdatedMillis;
    if (lastUpd == 0 || millis() - lastUpd >= (uint32_t)fetchIntervalMin * 60000UL) {
      isDTUNeedSend = true;
      lastFetchTime = millis();
    }
  }
  drawMain();
}


void handleSettingsKey(Keyboard_Class::KeysState &ks) {
  bool redraw = false;

  auto saveAndExit = [&]() {
    prefs.putInt(PREF_FETCH_INT,  fetchIntervalMin);
    prefs.putInt(PREF_SCREEN_OFF, screenOffSec);
    prefs.putInt(PREF_NOTIF_SEC,  notifWakeSec);
    prefs.putInt(PREF_BRIGHTNESS, displayBrightness);
    inSettings = false;
    drawMain();
  };

  if (ks.enter && settingsSel == 4) {   // AT透传
    saveAndExit();
    runPassthrough();
    return;
  }
  if (ks.enter && settingsSel == 5) {   // 固件更新
    saveAndExit();
    otaNeedStart = true;
    return;
  }

  for (char c : ks.word) {
    switch (c) {
      case ';':
        settingsSel = (settingsSel - 1 + SETTINGS_COUNT) % SETTINGS_COUNT;
        redraw = true; break;
      case '.':
        settingsSel = (settingsSel + 1) % SETTINGS_COUNT;
        redraw = true; break;
      case ',':
        if      (settingsSel == 0) fetchIntervalMin  = max(fetchIntervalMin  - 1, FETCH_INTERVAL_MIN_MIN);
        else if (settingsSel == 1) screenOffSec      = max(screenOffSec      - 5, SCREEN_OFF_MIN_SEC);
        else if (settingsSel == 2) notifWakeSec      = max(notifWakeSec      - 5, NOTIF_SEC_MIN);
        else if (settingsSel == 3) displayBrightness = max(displayBrightness - 5, BRIGHTNESS_MIN);
        if (settingsSel == 3) M5Cardputer.Display.setBrightness(displayBrightness);
        redraw = true;
        break;
      case '/':
        if      (settingsSel == 0) fetchIntervalMin  = min(fetchIntervalMin  + 1, FETCH_INTERVAL_MAX_MIN);
        else if (settingsSel == 1) screenOffSec      = min(screenOffSec      + 5, SCREEN_OFF_MAX_SEC);
        else if (settingsSel == 2) notifWakeSec      = min(notifWakeSec      + 5, NOTIF_SEC_MAX);
        else if (settingsSel == 3) displayBrightness = min(displayBrightness + 5, BRIGHTNESS_MAX);
        if (settingsSel == 3) M5Cardputer.Display.setBrightness(displayBrightness);
        redraw = true;
        break;
      case '`':
        saveAndExit(); return;
    }
  }

  if (redraw) drawSettings();
}


// =============================================================================
void screenWake() {
  setCpuFrequencyMhz(cpuBase());
  M5Cardputer.Display.setBrightness(displayBrightness);
  screenOn    = true;
  dtuSleeping = false;
  if (inSettings) drawSettings(); else drawMain();
}


void screenSleep() {
  if (otaRunning) return;   // OTA 进行中禁止息屏
  stopListening();
  screenOn    = false;
  dtuSleeping = true;
  M5Cardputer.Display.setBrightness(0);
  setCpuFrequencyMhz(cpuBase());
}


// =============================================================================
String uptimeStr() {
  uint32_t s = millis() / 1000;
  char buf[8];
  snprintf(buf, sizeof(buf), "%uh%02um", s / 3600, (s / 60) % 60);
  return String(buf);
}


String uptimeHMS() {
  uint32_t s = millis() / 1000;
  char buf[10];
  snprintf(buf, sizeof(buf), "%u:%02u:%02u", s / 3600, (s / 60) % 60, s % 60);
  return String(buf);
}


// =============================================================================
// drawTimeContent — 时间页: HH:MM 大字充满内容区
// 内容区 y=29..134 (高105), size=7 字高56px, 垂直中心 y=81 → top=53
// =============================================================================
void drawTimeContent() {
  canvas.setTextWrap(false);
  canvas.setTextSize(7);

  char tBuf[6];
  uint16_t color;
  if (ntpMillisAt != 0) {
    uint32_t elapsed = (millis() - ntpMillisAt) / 1000;
    uint32_t tod     = (ntpBaseSecs + elapsed) % 86400;
    snprintf(tBuf, sizeof(tBuf), "%02u:%02u", tod / 3600, (tod / 60) % 60);
    color = TFT_WHITE;
  } else {
    strcpy(tBuf, "--:--");
    color = (uint16_t)0x4208;
  }

  canvas.setTextColor(color, TFT_BLACK);
  int tw = canvas.textWidth(tBuf);
  canvas.setCursor((DISP_W - tw) / 2, 60);
  canvas.print(tBuf);
  canvas.setTextSize(1);
}


// =============================================================================
// drawDbContent — 分贝计
// 左半 x=0..126 (宽127) / 右半 x=128..239 (宽112) / 内容区 y=29..134 (高105)
// 右侧: 上1/3 (y=29..64) 状态 / 下2/3 (y=64..134) 峰值
// =============================================================================
void drawDbContent() {
  canvas.setTextWrap(false);

  // 垂直主分割线
  canvas.drawLine(127, 29, 127, 134, (uint16_t)0x4208);

  // ── 左侧: 当前 dB (size=7, 42×56px/char, 居中于左半内容区) ──────────────────
  // 内容区高105, size=7字高56 → 居中y=53, 稍向下偏移至y=60
  canvas.setTextSize(7);
  char dbStr[8];
  if (dbListening && dbCurrent > 0.5f) {
    snprintf(dbStr, sizeof(dbStr), "%.0f", dbCurrent);
    canvas.setTextColor(TFT_WHITE, TFT_BLACK);
  } else {
    strcpy(dbStr, "--");
    canvas.setTextColor((uint16_t)0x4208, TFT_BLACK);
  }
  canvas.setCursor((127 - canvas.textWidth(dbStr)) / 2, 60);
  canvas.print(dbStr);

  // ── 右侧上1/3: 监听状态 (y=29..64, 垂直中心 y=46) ───────────────────────────
  canvas.setTextSize(1);
  const int rx = 128;
  const int rw = 112;
  {
    const char *stateStr = dbListening ? "LISTENING" : "STOPPED";
    int sw     = canvas.textWidth(stateStr);
    int blockW = 6 + 4 + sw;
    int bx0    = rx + (rw - blockW) / 2;
    if (dbListening) {
      canvas.fillCircle(bx0 + 3, 46, 3, TFT_GREEN);
      canvas.setTextColor(TFT_GREEN, TFT_BLACK);
    } else {
      canvas.drawCircle(bx0 + 3, 46, 3, TFT_DARKGREY);
      canvas.setTextColor(TFT_DARKGREY, TFT_BLACK);
    }
    canvas.setCursor(bx0 + 10, 42);
    canvas.print(stateStr);
  }

  // 右侧内部分割线 (上1/3 与 下2/3 之间)
  canvas.drawLine(128, 64, 239, 64, (uint16_t)0x2104);

  // ── 右侧下2/3: 峰值 (y=64..134, 高70) ───────────────────────────────────────
  // 块: "Max"(size=2,高16) + 间距4 + 数字(size=4,高32) = 52px
  // 顶部 y = 64 + (70-52)/2 = 73
  {
    const int blockTop = 73;
    bool hasPeak = (dbMax > 0.5f);

    canvas.setTextSize(2);
    canvas.setTextColor(hasPeak ? (uint16_t)TFT_YELLOW : (uint16_t)0x4208, TFT_BLACK);
    int lw = canvas.textWidth("Max");
    canvas.setCursor(rx + (rw - lw) / 2, blockTop);
    canvas.print("Max");

    canvas.setTextSize(4);
    char maxStr[8];
    if (hasPeak) {
      snprintf(maxStr, sizeof(maxStr), "%.0f", dbMax);
      canvas.setTextColor(TFT_YELLOW, TFT_BLACK);
    } else {
      strcpy(maxStr, "--");
      canvas.setTextColor((uint16_t)0x4208, TFT_BLACK);
    }
    int mw = canvas.textWidth(maxStr);
    canvas.setCursor(rx + (rw - mw) / 2, blockTop + 20);
    canvas.print(maxStr);
  }
}


// =============================================================================
// drawStdHeader — 标准顶栏: 信号/时间/电池 + 运营商/标题/电压 + 分隔线
// =============================================================================
void drawStdHeader(const char *title) {
  drawTopRow();
  const uint16_t SB = 0x1082;
  canvas.fillRect(0, 14, DISP_W, 14, SB);
  canvas.setTextColor(TFT_GREEN, SB);
  {
    String cn = carrierName.isEmpty() ? "---" : carrierName;
    if ((int)cn.length() > 6) cn = cn.substring(0, 6);
    canvas.setCursor(3, 17);
    canvas.print(cn);
  }
  canvas.setTextColor(TFT_YELLOW, SB);
  canvas.setFont(&lgfx::fonts::efontCN_12);
  canvas.setCursor((DISP_W - canvas.textWidth(title)) / 2, 15);
  canvas.print(title);
  canvas.setFont(&fonts::Font0);
  if (batV > 0.5f) {
    char vStr[10];
    snprintf(vStr, sizeof(vStr), "%.2fV", batV);
    canvas.setTextColor(TFT_WHITE, SB);
    canvas.setCursor(DISP_W - canvas.textWidth(vStr) - 3, 17);
    canvas.print(vStr);
  }
  canvas.drawLine(0, 28, DISP_W, 28, TFT_DARKGREY);
}


