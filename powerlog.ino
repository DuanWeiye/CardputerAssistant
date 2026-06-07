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


