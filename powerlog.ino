// ==========================================================================
// powerlog.ino — 电池 + 电量曲线日志 (RTC 环形缓冲)
// (与 Cardputer_CatM.ino 同目录, Arduino 自动拼接为同一编译单元)
// ==========================================================================

// =============================================================================
// 电池
// =============================================================================
void updateBattery() {
  lastBatTime = millis();
  int32_t vmV = M5Cardputer.Power.getBatteryVoltage();
  if (vmV > 500) {
    batV   = vmV / 1000.0f;
    batPct = voltToPercent(batV);
  }
}


int voltToPercent(float v) {
  // LiPo 放电曲线线性插值: 3.7V≈标称50%, 主要容量集中在3.7-4.05V
  static const float vs[] = {3.00f,3.30f,3.45f,3.55f,3.65f,3.75f,3.85f,3.95f,4.05f,4.15f};
  static const int   ps[] = {    0,    5,   12,   25,   40,   55,   70,   80,   90,  100};
  if (v >= vs[9]) return 100;
  if (v <= vs[0]) return 0;
  for (int i = 1; i < 10; i++) {
    if (v <= vs[i]) {
      float t = (v - vs[i-1]) / (vs[i] - vs[i-1]);
      return (int)(ps[i-1] + t * (ps[i] - ps[i-1]) + 0.5f);
    }
  }
  return 0;
}


// =============================================================================
// 电量曲线日志 (RTC 环形缓冲)
// =============================================================================
void pwrlogInit() {
  // 校验: magic 不符 / 指针越界 → 视为冷启动或损坏, 重建
  if (pwrlogMagic != PWRLOG_MAGIC || pwrlogHead >= PWRLOG_CAP
        || pwrlogCount > PWRLOG_CAP) {
    pwrlogMagic = PWRLOG_MAGIC;
    pwrlogHead  = 0;
    pwrlogCount = 0;
  }
}


void pwrlogClear() {
  pwrlogMagic = PWRLOG_MAGIC;
  pwrlogHead  = 0;
  pwrlogCount = 0;
}


// 环形追加: 满了覆盖最旧
void pwrlogAppend() {
  PwrLogEntry e;
  // ts 取 NTP 推算的当天秒数 (仅作参考; 时长计算用样本索引差, 不依赖时钟)
  e.ts  = ntpSynced ? (ntpBaseSecs + (millis() - ntpMillisAt) / 1000) : 0;
  int32_t vmV = M5Cardputer.Power.getBatteryVoltage();
  e.mv  = (vmV > 0 && vmV < 65535) ? (uint16_t)vmV : 0;
  e.pct = (uint8_t)constrain(batPct, 0, 100);
  e.flags = 0;   // Cardputer 充电检测不可信, 不再记录充电位 (flags 暂留作预留)
  pwrlogBuf[pwrlogHead] = e;
  pwrlogHead = (pwrlogHead + 1) % PWRLOG_CAP;
  if (pwrlogCount < PWRLOG_CAP) pwrlogCount++;
}


// =============================================================================
// 串口导出 / 重置 (SPEC §5/§6: 屏上查看器之外仍保留串口 log 命令, 便于存档)
//   log      → 整条环以 CSV 打印 + 摘要
//   logclear → 清空
//   help     → 列命令
// Cardputer 无电流传感器, 故 CSV 只有 idx,ts,mv,pct; mA 为按 %/时间反推的估算。
// =============================================================================
void pwrlogDump() {
  if (pwrlogCount < 1) { Serial.println("[PWRLOG] empty"); return; }
  uint16_t start = (pwrlogCount == PWRLOG_CAP) ? pwrlogHead : 0;

  Serial.printf("[PWRLOG] count=%u period_s=%lu cap=%u mah=%d\n",
                pwrlogCount, (unsigned long)(PWRLOG_MS / 1000), PWRLOG_CAP, BATTERY_MAH);
  Serial.println("idx,ts,mv,pct");
  int   firstIdx = -1, lastIdx = -1;
  uint8_t firstPct = 0, lastPct = 0;
  for (uint16_t i = 0; i < pwrlogCount; i++) {
    PwrLogEntry &e = pwrlogBuf[(start + i) % PWRLOG_CAP];
    Serial.printf("%u,%lu,%u,%u\n", i, (unsigned long)e.ts, e.mv, e.pct);
    if (e.mv != 0) {
      if (firstIdx < 0) { firstIdx = i; firstPct = e.pct; }
      lastIdx = i; lastPct = e.pct;
    }
    if ((i & 31) == 31) Serial.flush();   // 让慢速 USB-CDC 读端跟得上
  }

  // ── 摘要: 按样本索引差(不依赖时钟)反推平均功耗 + 续航 ──
  float spanH = (pwrlogCount - 1) * (PWRLOG_MS / 1000.0f) / 3600.0f;
  int   dPct  = (firstIdx >= 0) ? (int)firstPct - (int)lastPct : 0;
  float dtH   = (firstIdx >= 0 && lastIdx > firstIdx)
                ? (lastIdx - firstIdx) * (PWRLOG_MS / 1000.0f) / 3600.0f : 0.0f;
  Serial.printf("[SUMMARY] span=%.2fh %d->%d%%", spanH, firstPct, lastPct);
  if (dPct > 0 && dtH > 0.0f) {
    float drawMa = (dPct / 100.0f * BATTERY_MAH) / dtH;
    float enduH  = (drawMa > 0.01f) ? (float)BATTERY_MAH / drawMa : 0.0f;
    Serial.printf(" drop=%d%%/%.2fh avg~%.1fmA endurance~%.1fh\n", dPct, dtH, drawMa, enduH);
  } else {
    Serial.println(" (insufficient discharge data)");
  }
  Serial.flush();
}


// 实时状态: CPU 频率 + BLE 连接态 + 电量 (随时排查)
void pwrlogStat() {
  const char *bs;
  switch (bleState) {
    case BLE_OFF:         bs = "OFF";       break;
    case BLE_IDLE:        bs = "IDLE";      break;
    case BLE_CONNECTED:   bs = "CONNECTED"; break;
    case BLE_BONDED_DISC: bs = "DISC";      break;
    default:              bs = "?";         break;
  }
  Serial.printf("[STAT] cpu=%uMHz ble_en=%d ble_state=%s  bat=%.2fV %d%%\n",
                (unsigned)getCpuFrequencyMhz(), bleEnabled ? 1 : 0, bs, batV, batPct);
  // ANCS 存活诊断: 排查"连着但不推" —— 看 NS/DS 活动龄 vs 上条通知龄
  if (bleEnabled && bleState == BLE_CONNECTED) {
    uint32_t now = millis();
    Serial.printf("[ANCS] sub=%s last_act=%lus last_notif=%lus conn=%lus probe=%s\n",
                  (ancsNS_h && ancsDS_h) ? "yes" : "NO",
                  ancsActMs   ? (unsigned long)((now - ancsActMs)   / 1000) : 0UL,
                  ancsNotifMs ? (unsigned long)((now - ancsNotifMs) / 1000) : 0UL,
                  ancsConnMs  ? (unsigned long)((now - ancsConnMs)  / 1000) : 0UL,
                  ancsProbeOut ? "waiting" : "idle");
  }
}


// 非阻塞行读取: 在 loop() 每轮调用一次
void checkSerialCommands() {
  static char buf[24];
  static uint8_t len = 0;
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n' || c == '\r') {
      if (len == 0) continue;
      buf[len] = 0; len = 0;
      for (char *p = buf; *p; p++) if (*p >= 'A' && *p <= 'Z') *p += 32;
      if      (!strcmp(buf, "log"))      pwrlogDump();
      else if (!strcmp(buf, "logclear")) { pwrlogClear(); Serial.println("[PWRLOG] cleared"); }
      else if (!strcmp(buf, "stat"))     pwrlogStat();
      else if (!strcmp(buf, "help"))     Serial.println("[CMD] log | logclear | stat | help");
      else Serial.printf("[CMD] unknown: '%s'\n", buf);
    } else if (len < sizeof(buf) - 1) {
      buf[len++] = c;
    } else {
      len = 0;   // 溢出 → 丢弃整行
    }
  }
}


// =============================================================================
// drawPowerContent — Page 6: 电量曲线 + 摘要 (内容区 y=29..134)
// =============================================================================
void drawPowerContent() {
  canvas.setTextSize(1);
  canvas.setTextWrap(false);

  if (pwrlogCount < 2) {
    canvas.setFont(&lgfx::fonts::efontCN_16);
    canvas.setTextColor(TFT_DARKGREY, TFT_BLACK);
    const char *m = "采集中...";
    canvas.setCursor((DISP_W - canvas.textWidth(m)) / 2, 72);
    canvas.print(m);
    canvas.setFont(&fonts::Font0);
    return;
  }

  uint16_t start = (pwrlogCount == PWRLOG_CAP) ? pwrlogHead : 0;

  // ── 一遍扫描: 判空 + 首末有效样本及其索引 (放电与否后续看 %趋势判断) ──
  uint16_t minMv = 0xFFFF, maxMv = 0;
  int   firstBatIdx = -1, lastBatIdx = -1;
  uint8_t firstBatPct = 0, lastBatPct = 0;
  for (uint16_t i = 0; i < pwrlogCount; i++) {
    PwrLogEntry &e = pwrlogBuf[(start + i) % PWRLOG_CAP];
    if (e.mv == 0) continue;
    if (e.mv < minMv) minMv = e.mv;
    if (e.mv > maxMv) maxMv = e.mv;
    if (firstBatIdx < 0) { firstBatIdx = i; firstBatPct = e.pct; }
    lastBatIdx = i; lastBatPct = e.pct;
  }

  if (maxMv == 0) {   // 没有任何有效电压样本
    canvas.setFont(&lgfx::fonts::efontCN_16);
    canvas.setTextColor(TFT_DARKGREY, TFT_BLACK);
    const char *m = "无电压数据";
    canvas.setCursor((DISP_W - canvas.textWidth(m)) / 2, 72);
    canvas.print(m);
    canvas.setFont(&fonts::Font0);
    return;
  }
  (void)minMv; (void)maxMv;   // 量程改为固定 (PWRLOG_VMIN/VMAX), 此处仅用于判空

  PwrLogEntry &cur = pwrlogBuf[(pwrlogHead + PWRLOG_CAP - 1) % PWRLOG_CAP];
  float spanH = (pwrlogCount - 1) * (PWRLOG_MS / 1000.0f) / 3600.0f;

  // ── 明细行 (y=31): 当前电压/电量 + 窗口跨度 ──
  canvas.setFont(&fonts::Font0);
  char hdr[24];
  snprintf(hdr, sizeof(hdr), "%.2fV  %d%%", cur.mv / 1000.0f, cur.pct);
  canvas.setTextColor(TFT_WHITE, TFT_BLACK);
  canvas.setCursor(6, 31);
  canvas.print(hdr);

  char spanStr[12];
  snprintf(spanStr, sizeof(spanStr), "%.1fh", spanH);
  canvas.setTextColor(TFT_DARKGREY, TFT_BLACK);
  canvas.setCursor(DISP_W - canvas.textWidth(spanStr) - 6, 31);
  canvas.print(spanStr);

  // ── 曲线区 (电压 vs 时间) ──
  const int gx0 = 6, gx1 = 233, gy0 = 44, gy1 = 114;
  canvas.drawRect(gx0, gy0, gx1 - gx0 + 1, gy1 - gy0 + 1, (uint16_t)0x2104);
  // Y 轴端点电压标注 (固定满电→没电量程)
  canvas.setTextColor(TFT_DARKGREY, TFT_BLACK);
  char vlab[8];
  snprintf(vlab, sizeof(vlab), "%.2f", PWRLOG_VMAX_MV / 1000.0f);
  canvas.setCursor(gx0 + 2, gy0 + 1);             canvas.print(vlab);
  snprintf(vlab, sizeof(vlab), "%.2f", PWRLOG_VMIN_MV / 1000.0f);
  canvas.setCursor(gx0 + 2, gy1 - 8);             canvas.print(vlab);

  int prevX = -1, prevY = -1;
  for (uint16_t i = 0; i < pwrlogCount; i++) {
    PwrLogEntry &e = pwrlogBuf[(start + i) % PWRLOG_CAP];
    if (e.mv == 0) { prevX = -1; continue; }
    int32_t cmv = e.mv;                            // 钳到固定量程内, 防止画出框外
    if (cmv < PWRLOG_VMIN_MV) cmv = PWRLOG_VMIN_MV;
    if (cmv > PWRLOG_VMAX_MV) cmv = PWRLOG_VMAX_MV;
    int x = gx0 + (int)((int32_t)i * (gx1 - gx0) / (pwrlogCount - 1));
    int y = gy1 - (int)((cmv - PWRLOG_VMIN_MV) * (gy1 - gy0) / (PWRLOG_VMAX_MV - PWRLOG_VMIN_MV));
    uint16_t col = TFT_CYAN;
    if (prevX >= 0) canvas.drawLine(prevX, prevY, x, y, col);
    else            canvas.drawPixel(x, y, col);
    prevX = x; prevY = y;
  }

  // ── 摘要行 (y=122): 放电跨度反推平均功耗 + 续航估算 ──
  canvas.setFont(&lgfx::fonts::efontCN_12);
  canvas.setTextColor(TFT_WHITE, TFT_BLACK);
  char ft[48];
  int dPct = (firstBatIdx >= 0) ? (int)firstBatPct - (int)lastBatPct : 0;
  float dtH = (firstBatIdx >= 0 && lastBatIdx > firstBatIdx)
              ? (lastBatIdx - firstBatIdx) * (PWRLOG_MS / 1000.0f) / 3600.0f : 0.0f;
  if (dPct > 0 && dtH > 0.0f) {
    float drawMa = (dPct / 100.0f * BATTERY_MAH) / dtH;
    float enduH  = (drawMa > 0.01f) ? (float)BATTERY_MAH / drawMa : 0.0f;
    snprintf(ft, sizeof(ft), "~%.0fmA 续航~%.1fh %d→%d%%",
             drawMa, enduH, firstBatPct, lastBatPct);
  } else {
    snprintf(ft, sizeof(ft), "-");           // 放电数据不足时仅显示占位符
  }
  canvas.setCursor((DISP_W - canvas.textWidth(ft)) / 2, 122);
  canvas.print(ft);

  // ── 清空待确认: 用红字提示覆盖摘要行 ──
  if (pwrlogClearArmed) {
    const char *cm = "再按 C 清空曲线";
    int cw = canvas.textWidth(cm);
    canvas.fillRect((DISP_W - cw) / 2 - 4, 120, cw + 8, 14, TFT_BLACK);
    canvas.setTextColor(TFT_RED, TFT_BLACK);
    canvas.setCursor((DISP_W - cw) / 2, 122);
    canvas.print(cm);
  }
  canvas.setFont(&fonts::Font0);
}


