// ==========================================================================
// net_dtu.ino — 蜂窝 DTU / AT 指令 / 数据获取与解析
// (与 Cardputer_CatM.ino 同目录, Arduino 自动拼接为同一编译单元)
// ==========================================================================

// 蜂窝当前是否在用 → 决定是否驻车省电。通知走 BLE, 故无操作时蜂窝基本没活干。
// 策略: 仅"用户主动操作(近期按过键)亮屏"才保持在线 → 数据页随翻随出、不等重附着;
//   而"通知弹窗亮屏"是 BLE 来的、没按键(line 704 不刷 lastKeyTime)→ 不唤醒蜂窝, 白省一次。
//   省电大头在无操作/灭屏(占全天 ~90%)。Chat 轮询/OTA 即使灭屏也要在线。
static bool cellularNeeded() {
  bool userActive = screenOn && (millis() - lastKeyTime < (uint32_t)screenOffSec * 1000UL);
  if (userActive)             return true;   // 主动操作中: 保持在线, 用起来无延迟
  if (chatState != CHAT_IDLE) return true;   // Chat 提交/轮询中(灭屏也要继续)
  if (otaNeedStart)           return true;   // OTA 待启动
  return false;
}

// =============================================================================
// DTU FreeRTOS 任务
// =============================================================================
void TaskDTU(void *pvParameters) {
  (void)pvParameters;

  uint32_t nextCheckTime = 0;
  bool     edrxChecked   = false;   // 附着后一次性复读 CEDRXRDP 的哨兵
  uint32_t cellIdleSince = 0;       // 蜂窝变为"不需要"的起始时刻(0=正需要); 驻车滞回用
  uint32_t wakeStartMs   = 0;       // 唤醒(CFUN=1)发出时刻, 0=未在唤醒; 用于计时+快轮询

  Serial2.setRxBufferSize(16384);  // 默认256字节不足以缓冲大二进制块, 防止OTA SHREAD溢出
  Serial2.begin(CATM_BAUD, SERIAL_8N1, CATM_RX_PIN, CATM_TX_PIN);
  Serial2.flush();
  vTaskDelay(300);

  while (!ResetDTU()) {
    isDTUNeedSend = false;
    isDTUBusy     = false;
    isDTUReady    = false;
    statusLine    = "DTU init fail, retry...";
    vTaskDelay(10000);
  }
  isDTUBusy  = false;
  statusLine = "DTU OK, checking net...";

  int noRespCount = 0;

  bool prevScreenOn = true;

  while (true) {
    if (passthroughMode) { vTaskDelay(50); continue; }

    // 灭屏→亮屏 跳变: 立即刷新一次状态(否则驻车期 5min 间隔会让信号/状态显示滞后)
    if (screenOn && !prevScreenOn) nextCheckTime = 0;
    prevScreenOn = screenOn;

#if DTU_AUTO_PARK
    // ── 蜂窝按需驻车/唤醒 ──────────────────────────────────────────────────────
    {
      bool needed = cellularNeeded();
      if (needed) cellIdleSince = 0;
      else if (cellIdleSince == 0) cellIdleSince = millis();

      // 驻车: 不需要蜂窝持续 DTU_PARK_IDLE_MS → 关射频
      if (!dtuParked && !needed && cellIdleSince &&
          (uint32_t)(millis() - cellIdleSince) >= DTU_PARK_IDLE_MS && !isDTUBusy) {
        isDTUBusy = true;
        logLine("DTU park CFUN=0");
        Serial.println("[DTU] park (radio off)");
        SendATCommand("AT+CNACT=0,0", 5000);    // 去激活承载
        SendATCommand("AT+CFUN=0",   8000);     // 关射频(UART 不睡, 软件可 CFUN=1 唤醒, 不踩 DTR 死锁)
        dtuParked   = true;
        isDTUReady  = false;
        wakeStartMs = 0;
        sigLevel    = 0;
        statusLine  = "蜂窝休眠";
        isDTUBusy   = false;
      }

      // 唤醒: 重新需要蜂窝 → CFUN=1, 之后交给下方 CheckDTUStatus 走注册/PDP
      if (dtuParked && needed && !isDTUBusy) {
        isDTUBusy = true;
        wakeStartMs = millis();
        logLine("DTU wake CFUN=1");
        Serial.println("[DTU] wake (radio on)");
        statusLine = "蜂窝唤醒中...";
        SendATCommand("AT+CFUN=1", 10000);
        dtuParked     = false;
        isDTUReady    = false;
        nextCheckTime = 0;                       // 让下方 CheckDTUStatus 立即跑
        isDTUBusy     = false;
      }

      // 唤醒完成计时(CheckDTUStatus 置 isDTUReady 后), 把耗时打到日志+屏幕看延迟
      if (wakeStartMs && isDTUReady) {
        uint32_t dt = millis() - wakeStartMs;
        wakeStartMs = 0;
        Serial.printf("[DTU] wake->ready %lums\n", (unsigned long)dt);
        logLine("wake ready " + String(dt / 1000) + "s");
        statusLine = "已联网 " + String(dt / 1000) + "s";
      }
    }
#endif

    {
      if (!dtuParked && (uint32_t)millis() > nextCheckTime && !isDTUBusy) {
        isDTUBusy  = true;
        isDTUReady = CheckDTUStatus();

        if (statusLine == "No AT response") {
          noRespCount++;
          if (noRespCount >= 3) {
            noRespCount = 0;
            isDTUReady  = false;
            statusLine  = "Module hung, rebooting...";
            logLine("=== hung, reboot ===");
            wakeupDTU();
            SendATCommand("AT+CSCLK=0", 2000);
            vTaskDelay(500);
            SendATCommand("AT+CREBOOT", 18000);
            vTaskDelay(2000);
            isDTUBusy = false;
            while (!ResetDTU()) {
              statusLine = "DTU restart fail...";
              logLine("ResetDTU failed, retry...");
              vTaskDelay(10000);
            }
            isDTUBusy  = false;
            statusLine = "Restarted, checking...";
            logLine("Restarted OK");
            nextCheckTime = 0;
            continue;
          }
        } else {
          noRespCount = 0;
        }

        // 唤醒中(还没 ready) → 2s 快轮询抢注册; 灭屏驻车 → 5min; 亮屏 → 正常 15-30s
        nextCheckTime = (uint32_t)millis() +
            (wakeStartMs ? 2000UL
                         : (!screenOn ? CHECK_DTU_INTERVAL_SLEEP_MS
                                      : (isDTUReady ? CHECK_DTU_INTERVAL_GOOD_MS : CHECK_DTU_INTERVAL_POOR_MS)));
        isDTUBusy = false;
      }

      // eDRX 协商结果须在附着稳定后才准(init 里读得太早恒为 0)。附着 OK 后复读一次记录实际批的周期。
      if (isDTUReady && !edrxChecked && !isDTUBusy) {
        edrxChecked = true;
        isDTUBusy = true;
        String r = SendATCommand("AT+CEDRXRDP", 2000);
        logLine("eDRX(post) " + r);
        isDTUBusy = false;
      }

      if (isDTUReady && !isDTUBusy && otaNeedStart) {   // 驻车时先被 cellularNeeded 唤醒, ready 后再 OTA
        isDTUBusy   = true;
        otaNeedStart = false;
        performOTA();
        isDTUBusy   = false;
      }

      if (isDTUReady && !isDTUBusy && isDTUNeedSend) {
        isDTUBusy = true;
        fetchAllData();
        isDTUNeedSend = false;
        isDTUBusy     = false;
      }

      // ── Chat: 提交 task ──
      if (isDTUReady && !isDTUBusy && chatState == CHAT_SUBMIT) {
        isDTUBusy = true;
        chatSubmit();
        isDTUBusy = false;
      }

      // ── Chat: 轮询 result ──
      if (isDTUReady && !isDTUBusy && chatState == CHAT_POLLING
          && (uint32_t)millis() >= chatPollNext) {
        isDTUBusy = true;
        chatPoll();
        isDTUBusy = false;
      }
    }

    vTaskDelay(100);
  }
}


// =============================================================================
// ResetDTU
// =============================================================================
bool ResetDTU() {
  String ret;
  Serial.println("ResetDTU(): Start.");
  logLine("=== ResetDTU ===");

  statusLine = "Probing module...";
  ret = SendATCommand("AT", 2000);
  bool alive = ret.indexOf("|OK|") != -1;
  logLine(alive ? "Module alive" : "No response");

  if (!alive) {
    statusLine = "Rebooting module...";
    logLine("CREBOOT...");
    ret = SendATCommand("AT+CREBOOT", 16000);
    if (ret.indexOf("|RDY|") == -1) {
      logLine("CFUN=1,1...");
      ret = SendATCommand("AT+CFUN=1,1", 16000);
      if (ret.indexOf("|RDY|") == -1) {
        logLine("Reboot failed");
        return false;
      }
    }
    logLine("Module rebooted");
    ntpSynced   = false;
    ntpMillisAt  = 0;
    ntpBaseSecs  = 0;
  }

  SendATCommand("ATE0", 2000);
  SendATCommand("AT+CMEE=2", 2000);   // 详细错误报告: 区分"配置层秒拒"vs"TLS握手失败" (指南 §0/§3)
  SendATCommand("AT+CSCLK=0", 2000);
  logLine("CSCLK=0 (clear NVM sleep)");

  // ⚠️必须: 模块可能被蜂窝驻车(CFUN=0)留在最小功能态(射频关+SIM NOT READY)。
  // ResetDTU 探到"模块活着"会跳过重启, 但默认它是 CFUN=1 → 不补这条就会卡在 SIM not ready 死循环。
  SendATCommand("AT+CFUN=1", 10000);
  vTaskDelay(1500);                   // 给 SIM/射频上电一点时间, 后面 CPIN 还有重试兜底
  logLine("CFUN=1 (ensure full func)");

  statusLine = "Checking LTE-M mode...";
  bool needCnmp = true, needCmnb = true;
  ret = SendATCommand("AT+CNMP?", 2000);
  if (ret.indexOf("+CNMP: 38") != -1) { needCnmp = false; logLine("CNMP=38 OK"); }
  ret = SendATCommand("AT+CMNB?", 2000);
  if (ret.indexOf("+CMNB: 1")  != -1) { needCmnb = false; logLine("CMNB=1 OK");  }

  if (needCnmp || needCmnb) {
    statusLine = "Setting LTE-M mode...";
    logLine("Set CNMP=38 CMNB=1");
    if (needCnmp) { SendATCommand("AT+CNMP=38", 3000); vTaskDelay(1000); }
    if (needCmnb) { SendATCommand("AT+CMNB=1",  3000); }
    vTaskDelay(4000);
    ret = SendATCommand("AT", 2000);
    if (ret.indexOf("|OK|") == -1) {
      logLine("Post-CMNB probe fail, waiting...");
      vTaskDelay(6000);
      ret = SendATCommand("AT", 2000);
      if (ret.indexOf("|OK|") == -1) {
        logLine("Module lost after CMNB");
        statusLine = "Module lost after CMNB";
        return false;
      }
    }
    logLine("LTE-M mode set OK");
  } else {
    logLine("LTE-M mode already OK");
  }

  statusLine = "Configuring APN...";
  ret = SendATCommand("AT+CNCFG=0,1,\"" + String(CATM_APN) + "\"", 3000);
  if (ret.indexOf("|OK|") == -1) {
    logLine("APN cfg fail");
    return false;
  }
  logLine("APN=" CATM_APN);

  SendATCommand("AT+CEREG=0", 2000);
  SendATCommand("AT+CPSMS=0", 2000);

  // eDRX: 拉长 CAT-M1 空闲寻呼周期省射频功耗。Act_type=4=WB-S1(LTE-M); 请求 163.84s("1001")。
  //   设备纯 pull + 通知走 BLE → 不需下行可达性, 故可放长。批不批由网络(KDDI/povo)定,
  //   CEDRXRDP 读回实际值仅记录, 失败不影响联网(此时已附着)。
  //   ⚠️ 仍保持 CSCLK=0/PSM=0: eDRX 不睡 UART(AT 随时可响应), 与当年 CSCLK/DTR 死锁无关。
  SendATCommand("AT+CEDRXS=1,4,\"1001\"", 2000);
  ret = SendATCommand("AT+CEDRXRDP", 2000);
  logLine("eDRX " + ret);

  statusLine = "Checking SIM...";
  bool simReady = false;
  for (int i = 0; i < 3; i++) {
    ret = SendATCommand("AT+CPIN?", 3000);
    if (ret.indexOf("+CPIN: READY") != -1) { simReady = true; break; }
    vTaskDelay(1000);
  }
  if (!simReady) {
    logLine("SIM not ready");
    statusLine = "No SIM or not ready";
    return false;
  }
  logLine("SIM ready");
  return true;
}


// =============================================================================
// catmAddrIsIPv4 — 解析 AT+CNACT? 的地址, 判断是否为可用的点分十进制 IPv4
// 含冒号(IPv6) 或 0.0.0.0/空 → false。 服务器仅 IPv4 时, IPv6 PDP 必连不上 (指南 §7)
// =============================================================================
bool catmAddrIsIPv4(const String &cnactResp) {
  int p = cnactResp.indexOf("+CNACT: 0,1,");
  if (p < 0) return false;
  int q1 = cnactResp.indexOf('"', p);
  if (q1 < 0) return false;
  int q2 = cnactResp.indexOf('"', q1 + 1);
  if (q2 <= q1) return false;
  String ip = cnactResp.substring(q1 + 1, q2);
  ip.trim();
  if (ip.length() == 0)        return false;
  if (ip.indexOf(':') >= 0)    return false;   // IPv6
  if (ip == "0.0.0.0")         return false;
  return ip.indexOf('.') > 0;                  // 形如 a.b.c.d
}


// =============================================================================
// catmForceIPv4 — 强制纯 IPv4 PDP 并重激活承载 (指南 §7①)
// povo.jp 等 LTE-M 运营商常只批 IPv6-only PDP → SHCONN 连 IPv4-only 服务器必失败。
// CNCFG(ip_type=1) 不足以推翻已协商的承载, 真正决定的是附着时 CGDCONT 的 PDP 类型,
// 故须 CFUN=0 脱网 → CGDCONT 钉死 "IP" → CFUN=1 重附着。
// =============================================================================
bool catmForceIPv4() {
  String ret;
  logLine("Force IPv4 PDP...");
  statusLine = "Forcing IPv4...";
  SendATCommand("AT+CNACT=0,0", 5000);                          // 先去激活旧承载
  SendATCommand("AT+CFUN=0", 8000);                             // 脱网才能改 PDP 类型
  SendATCommand("AT+CGDCONT=1,\"IP\",\"" CATM_APN "\"", 3000);  // "IP"=纯 IPv4
  SendATCommand("AT+CFUN=1", 10000);                            // 重附着, 用 IPv4 协商承载

  bool reg = false;                                             // 等注册 (最多 ~30s)
  for (int i = 0; i < 15; i++) {
    ret = SendATCommand("AT+CEREG?", 3000);
    int ci = ret.indexOf("+CEREG:");
    if (ci >= 0) {
      int co = ret.indexOf(",", ci);
      if (co >= 0) { char s = ret.charAt(co + 1); if (s == '1' || s == '5') { reg = true; break; } }
    }
    vTaskDelay(2000);
  }
  if (!reg) { logLine("IPv4: not registered"); return false; }

  SendATCommand("AT+CNCFG=0,1,\"" CATM_APN "\"", 3000);         // APP PDP 也声明 IPv4
  SendATCommand("AT+CNACT=0,1", 10000);                         // 激活
  ret = SendATCommand("AT+CNACT?", 5000);
  bool ok = catmAddrIsIPv4(ret);
  logLine(ok ? "IPv4 PDP OK" : "IPv4 still failing");
  return ok;
}


// =============================================================================
// CheckDTUStatus
// =============================================================================
bool CheckDTUStatus() {
  String ret;

  statusLine = "Checking signal...";
  ret = SendATCommand("AT+CSQ", 5000);

  if (ret.indexOf("|OK|") == -1) {
    sigLevel   = 0;
    statusLine = "No AT response";
    return false;
  }

  {
    int st  = ret.indexOf("+CSQ: ") + 6;
    int en  = ret.indexOf(",", st);
    int rssi = (st > 5 && en > st) ? ret.substring(st, en).toInt() : 99;
    if      (rssi > 24 && rssi <= 31) sigLevel = 5;
    else if (rssi > 18)               sigLevel = 4;
    else if (rssi > 12)               sigLevel = 3;
    else if (rssi > 6)                sigLevel = 2;
    else if (rssi >= 0 && rssi < 99)  sigLevel = 1;
    else                              sigLevel = 0;
    logLine("CSQ rssi=" + String(rssi) + " bars=" + String(sigLevel));
  }

  statusLine = "Checking net...";
  ret = SendATCommand("AT+CPSI?", 5000);

  {
    int cs = ret.indexOf("+CPSI: ");
    if (cs >= 0) {
      int ce = ret.indexOf("|", cs + 7);
      String cv = ret.substring(cs + 7, ce > 0 ? ce : cs + 60);
      cv.trim();
      logLine("CPSI: " + cv.substring(0, 45));
    } else {
      logLine("CPSI: (no response)");
    }
  }

  bool catMOnline = (ret.indexOf("CAT-M") != -1  && ret.indexOf("Online") != -1);
  bool anyOnline  = (ret.indexOf("Online")  != -1);
  bool searching  = (ret.indexOf("Searching") != -1);
  bool noService  = (ret.indexOf("NO SERVICE") != -1 || ret.indexOf("NO SERV") != -1);

  if (noService)  { statusLine = "No service";   return false; }
  if (searching)  { statusLine = "Searching..."; return false; }
  if (!anyOnline) {
    ret = SendATCommand("AT+CEREG?", 5000);
    int ci = ret.indexOf("+CEREG:");
    bool reg = false;
    if (ci != -1) {
      int co = ret.indexOf(",", ci);
      if (co != -1) { char s = ret.charAt(co + 1); reg = (s == '1' || s == '5'); }
    }
    if (!reg) {
      statusLine = "Not registered";
      logLine("Not registered");
      return false;
    }
  }

  if (sigLevel == 0) sigLevel = 1;

  ret = SendATCommand("AT+COPS?", 5000);
  {
    int q1 = ret.indexOf('"');
    if (q1 >= 0) {
      int q2 = ret.indexOf('"', q1 + 1);
      if (q2 > q1) {
        carrierName = ret.substring(q1 + 1, q2);
        logLine("Carrier: " + carrierName);
      }
    }
  }

  statusLine = "Checking PDP...";
  ret = SendATCommand("AT+CNACT?", 5000);
  if (catmAddrIsIPv4(ret)) {
    statusLine = catMOnline ? "LTE-M OK" : "Network OK";
    logLine("PDP active (IPv4)");
    return true;
  }

  // 已激活但地址非 IPv4 ⇒ IPv6-only PDP (povo.jp 常见)。服务器仅 IPv4 → 必须重附着钉死 IPv4
  bool isIPv6 = (ret.indexOf("+CNACT: 0,1,") >= 0);

  if (!isIPv6) {                       // 尚未激活: 先常规激活一次
    statusLine = "Activating PDP...";
    logLine("PDP activating...");
    SendATCommand("AT+CNACT=0,1", 10000);
    ret = SendATCommand("AT+CNACT?", 5000);
    if (catmAddrIsIPv4(ret)) {
      statusLine = catMOnline ? "LTE-M OK" : "Network OK";
      logLine("PDP activated (IPv4)");
      return true;
    }
    isIPv6 = (ret.indexOf("+CNACT: 0,1,") >= 0);
  }

  // 仍拿不到 IPv4 (IPv6-only 或激活失败) → 强制纯 IPv4 重附着 (指南 §7)
  if (isIPv6) logLine("PDP is IPv6-only, forcing IPv4");
  if (catmForceIPv4()) {
    statusLine = catMOnline ? "LTE-M OK" : "Network OK";
    return true;
  }

  statusLine = "PDP failed";
  logLine("PDP failed");
  return false;
}


// =============================================================================
// doShGet
// =============================================================================
String doShGet(String path, int &outCode) {
  outCode = 0;
  logLine("GET " + path.substring(0, 20));
  String ret = SendATCommand("AT+SHREQ=\"" + path + "\",1", 30000);

  int ci = ret.indexOf("\"GET\",");
  if (ci < 0) { logLine("No SHREQ resp"); return ""; }

  String ac  = ret.substring(ci + 6);
  outCode    = ac.substring(0, ac.indexOf(",")).toInt();
  int ls     = ac.indexOf(",") + 1;
  int le     = ac.lastIndexOf("|");
  if (le <= ls) le = ac.length();
  String lenStr = ac.substring(ls, le);
  lenStr.trim();
  int blen = lenStr.toInt();
  logLine("HTTP " + String(outCode) + " len=" + lenStr);

  if (outCode < 200 || outCode >= 300 || blen == 0) return "";

  ret = SendATCommand("AT+SHREAD=0," + lenStr, 10000);

  int hdrPos  = ret.indexOf("+SHREAD:");
  int pipePos = (hdrPos >= 0) ? ret.indexOf("|", hdrPos + 8) : -1;
  int start   = (pipePos >= 0) ? pipePos + 1 : -1;
  if (start < 0 || (int)ret.length() <= start) { logLine("SHREAD parse fail"); return ""; }

  String body = ret.substring(start, start + min(blen, (int)ret.length() - start));
  Serial.printf("doShGet body=[%s]\n", body.c_str());
  return body;
}


// =============================================================================
// fetchAllData — 一次连接刷新全部数据页 (Claude/DGX/Home)
// =============================================================================
void fetchAllData() {
  String ret;
  Serial.println("fetchAllData(): start page=" + String(currentPage));
  lastResponse = "";

  SendATCommand("AT+SHDISC", 3000);
  vTaskDelay(500);

  // ── NTP 时钟同步 (仅首次) ──
  if (!ntpSynced) {
    statusLine = "NTP sync...";
    logLine("NTP sync...");
    ret = SendATCommand("AT+CCLK?", 2000);

    SendATCommand("AT+CNTP=\"ntp.nict.jp\",36", 3000);
    ret = SendATCommand("AT+CNTP", 12000);
    if (ret.indexOf("+CNTP: 1") != -1 || ret.indexOf("+CNTP:1") != -1) {
      ntpSynced = true;
      ret = SendATCommand("AT+CCLK?", 2000);
      logLine("NTP OK");
      {
        int q1 = ret.indexOf('"');
        int q2 = ret.indexOf('"', q1 + 1);
        if (q1 >= 0 && q2 > q1) {
          String cclk = ret.substring(q1 + 1, q2);
          if (cclk.length() >= 17) {
            int hh = cclk.substring(9, 11).toInt();
            int mm = cclk.substring(12, 14).toInt();
            int ss = cclk.substring(15, 17).toInt();
            ntpBaseSecs = (uint32_t)(hh * 3600 + mm * 60 + ss);
            ntpMillisAt = millis();
          }
        }
      }
    } else {
      SendATCommand("AT+CCLK=\"26/05/21,00:00:00+36\"", 2000);
      ntpSynced = true;
      logLine("NTP fail, approx");
    }
  }

  // ── HTTP session 配置 ──
  statusLine = "HTTP config...";
  const char *serverUrl = SERVER_BASE;
  bool urlOk = false;
  for (int attempt = 0; attempt < 2 && !urlOk; attempt++) {
    if (attempt > 0) {
      logLine("URL cfg retry...");
      SendATCommand("AT+SHDISC", 2000);
      vTaskDelay(1000);
    }
    ret = SendATCommand("AT+SHCONF=\"URL\",\"" + String(serverUrl) + "\"", 5000);
    urlOk = (ret.indexOf("|OK|") != -1);
  }
  if (!urlOk) {
    logLine("URL cfg fail");
    statusLine = "URL cfg fail";
    return;
  }
  SendATCommand("AT+SHCONF=\"BODYLEN\",1024",  5000);
  SendATCommand("AT+SHCONF=\"HEADERLEN\",350", 5000);

  // ── HTTPS SSL 配置 ──
  SendATCommand("AT+CSSLCFG=\"ignorertctime\",1,1",          3000);
  SendATCommand("AT+CSSLCFG=\"sslversion\",1,3",              3000);
  SendATCommand("AT+CSSLCFG=\"sni\",1,\"" SERVER_SSL_HOST "\"", 3000);
  SendATCommand("AT+SHSSL=1,\"\"", 3000);

  // ── 连接 ──
  statusLine = "Connecting...";
  logLine("SHCONN...");
  ret = SendATCommand("AT+SHCONN", 10000);
  if (ret.indexOf("|OK|") == -1) {
    statusLine = "Connect fail";
    logLine("Connect fail");
    return;
  }
  logLine("Connected");

  ret = SendATCommand("AT+SHSTATE?", 5000);
  if (ret.indexOf("+SHSTATE: 1") == -1) {
    statusLine = "Not connected";
    logLine("SHSTATE not 1");
    SendATCommand("AT+SHDISC", 5000);
    return;
  }

  int    code = 0;
  String body;

  // ── 全量刷新: 同一条连接里依次拉三个数据页 (连接建立是大头, 多两笔 GET 能耗可忽略) ──
  statusLine = "Fetching usage...";
  body = doShGet(PATH_CLAUDE, code);
  if (code == 200 && body.length() > 10) { parseClaudeData(body); claudeFetchFailed = false; }
  else claudeFetchFailed = true;

  statusLine = "Fetching DGX...";
  body = doShGet(PATH_DGX, code);
  if (code == 200 && body.length() > 20) { parseDgxData(body); dgxFetchFailed = false; }
  else dgxFetchFailed = true;

  statusLine = "Fetching home...";
  body = doShGet(PATH_HOME, code);
  if (code == 200 && body.length() > 10) { parseHomeData(body); homeFetchFailed = false; }
  else homeFetchFailed = true;

  SendATCommand("AT+SHDISC", 5000);
  statusLine = "OK " + uptimeStr();
  Serial.println("fetchAllData(): done");
}


// =============================================================================
// parseClaudeData
// =============================================================================
void parseClaudeData(String json) {
  claudeData = ClaudeInfo();
  json.replace("|", "");

  auto getFloat = [](const String &h, const String &key) -> float {
    int i = h.indexOf(key);
    if (i < 0) return 0.0f;
    int s = i + key.length();
    int e = s;
    while (e < (int)h.length() && (isDigit(h[e]) || h[e] == '.' || h[e] == '-')) e++;
    return h.substring(s, e).toFloat();
  };

  auto getString = [](const String &h, const String &key) -> String {
    int i = h.indexOf(key);
    if (i < 0) return "";
    int s = i + key.length();
    int e = h.indexOf('"', s);
    return (e > s) ? h.substring(s, e) : "";
  };

  int fhS = json.indexOf("\"five_hour\"");
  int fhE = json.indexOf("}", fhS);
  if (fhS >= 0 && fhE > fhS) {
    String sec = json.substring(fhS, fhE + 1);
    claudeData.fiveHrPct   = getFloat(sec, "\"available_pct\":");
    claudeData.fiveHrReset = getString(sec, "\"resets_at\":\"");
  }

  int sdS = json.indexOf("\"seven_day\"");
  int sdE = json.indexOf("}", sdS);
  if (sdS >= 0 && sdE > sdS) {
    String sec = json.substring(sdS, sdE + 1);
    claudeData.sevenDayPct   = getFloat(sec, "\"available_pct\":");
    claudeData.sevenDayReset = getString(sec, "\"resets_at\":\"");
  }

  int euS = json.indexOf("\"extra_usage\"");
  int euE = json.indexOf("}", euS);
  if (euS >= 0 && euE > euS) {
    String sec = json.substring(euS, euE + 1);
    claudeData.extraEnabled = (sec.indexOf("\"enabled\":true") >= 0);
    claudeData.extraRemain  = getFloat(sec, "\"remaining_usd\":");
    claudeData.extraUsed    = getFloat(sec, "\"used_usd\":");
  }

  claudeData.updatedAt  = getString(json, "\"updated_at\":\"");
  claudeUpdatedMillis   = millis();
  claudeData.valid      = true;

  Serial.printf("parseClaudeData: 5h=%.1f%% 7d=%.1f%% ex=%.2f/%.2f\n",
    claudeData.fiveHrPct, claudeData.sevenDayPct,
    claudeData.extraUsed, claudeData.extraRemain);
  logLine("Claude OK");
}


// =============================================================================
// parseDgxData
// =============================================================================
void parseDgxData(String json) {
  dgxData = DgxInfo();
  json.replace("|", "");

  auto getInt = [](const String &h, const String &key) -> int {
    int i = h.indexOf(key);
    if (i < 0) return 0;
    int s = i + key.length();
    int e = s;
    while (e < (int)h.length() && (isDigit(h[e]) || h[e] == '-')) e++;
    return h.substring(s, e).toInt();
  };

  dgxData.memPct  = getInt(json, "\"used_pct\":");
  dgxData.memGb   = getInt(json, "\"used_gb\":");
  dgxData.tempC   = getInt(json, "\"temp_c\":");
  dgxData.powerW  = getInt(json, "\"power_w\":");
  dgxUpdatedMillis = millis();
  dgxData.valid   = true;

  Serial.printf("parseDgxData: mem=%d%%(%dG) temp=%dC pwr=%dW\n",
    dgxData.memPct, dgxData.memGb, dgxData.tempC, dgxData.powerW);
  logLine("DGX OK");
}


// =============================================================================
// parseHomeData
// =============================================================================
void parseHomeData(String json) {
  homeData = HomeInfo();
  json.replace("|", "");

  auto getFloat = [](const String &h, const String &key) -> float {
    int i = h.indexOf(key);
    if (i < 0) return 0.0f;
    int s = i + key.length();
    int e = s;
    while (e < (int)h.length() && (isDigit(h[e]) || h[e] == '.' || h[e] == '-')) e++;
    return h.substring(s, e).toFloat();
  };

  homeData.temp  = getFloat(json, "\"Temp\":");
  homeData.hum   = getFloat(json, "\"Hum\":");
  homeUpdatedMillis = millis();
  homeData.valid = true;

  Serial.printf("parseHomeData: temp=%.1f hum=%.1f\n", homeData.temp, homeData.hum);
  logLine("Home OK");
}


// =============================================================================
// SendATCommand
// =============================================================================
String SendATCommand(String cmd, unsigned long timeout) {
  String ret;
  if (!Serial2) return ret;

  Serial2.flush();
  while (Serial2.available()) Serial2.read();
  Serial2.println(cmd);

  unsigned long t0 = millis();
  while (millis() - t0 < timeout) {
    if (Serial2.available()) {
      char c = Serial2.read();
      if (c == '\r' || c == '\n') c = '|';
      ret += c;
      while (ret.indexOf("||") >= 0) ret.replace("||", "|");
    }

    if (cmd.startsWith("AT+CREBOOT") || cmd.startsWith("AT+CFUN=1,1")) {
      if (ret.indexOf("|RDY|") != -1) {
        uint32_t rdyAt = millis();
        while (millis() - rdyAt < 4000) {
          if (Serial2.available()) {
            char c = Serial2.read();
            if (c == '\r' || c == '\n') c = '|';
            ret += c;
            while (ret.indexOf("||") >= 0) ret.replace("||", "|");
          }
          delay(1);
        }
        while (Serial2.available()) Serial2.read();
        break;
      }
    } else if (cmd == "AT+CNTP") {
      if (ret.indexOf("+CNTP:") != -1 && ret.endsWith("|")) break;
    } else if (cmd.startsWith("AT+SHREQ=")) {
      if (ret.indexOf("+SHREQ") != -1 && ret.endsWith("|")) break;
    } else if (cmd.startsWith("AT+CNACT=")) {
      if ((ret.indexOf("+APP PDP") != -1 || ret.indexOf("+CNACT:") != -1)
          && ret.endsWith("|")) break;
      if (ret.indexOf("|ERROR|") != -1) break;
    } else if (cmd.startsWith("AT+SHREAD=")) {
      if (ret.indexOf("+SHREAD:") != -1) {
        int commaIdx = cmd.lastIndexOf(',');
        int reqLen   = (commaIdx >= 0) ? cmd.substring(commaIdx + 1).toInt() : 0;
        int minLen   = 14 + (int)String(reqLen).length() + reqLen;
        if ((int)ret.length() >= minLen && ret.endsWith("|")) break;
      }
    } else {
      if (ret.endsWith("|OK|") || ret.endsWith("|ERROR|")) break;
    }

    delay(1);
  }

  Serial.printf("AT [%s] -> [%s] %ums\n",
                cmd.c_str(), ret.c_str(), (unsigned)(millis() - t0));
  return ret;
}


// =============================================================================
// logLine
// =============================================================================
void logLine(String msg) {
  if ((int)msg.length() > 30) msg = msg.substring(0, 30);
  consoleLog += "[" + uptimeHMS() + "] " + msg + "\n";
  const int MAX_LEN = 900;
  if ((int)consoleLog.length() > MAX_LEN) {
    int removeUpto = (int)consoleLog.length() - MAX_LEN;
    int nl = consoleLog.indexOf('\n', removeUpto);
    consoleLog = (nl >= 0) ? consoleLog.substring(nl + 1) : "";
  }
}


// =============================================================================
// wakeupDTU
// =============================================================================
void wakeupDTU() {
  Serial2.write((uint8_t)0x00);
  Serial2.flush();
  vTaskDelay(pdMS_TO_TICKS(300));
  while (Serial2.available()) Serial2.read();
}


// =============================================================================
// AT 透传模式
// =============================================================================
void runPassthrough() {
  passthroughMode = true;
  uint32_t waitT = millis();
  while (isDTUBusy && millis() - waitT < 3000) delay(50);

  Serial2.write((uint8_t)0xFF);
  delay(200);
  while (Serial2.available()) Serial2.read();
  Serial2.println("AT+CSCLK=0");
  delay(400);
  while (Serial2.available()) Serial2.read();

  String rxBuf  = "";
  String cmdBuf = "";
  bool   redraw = true;

  auto drawPT = [&]() {
    canvas.fillSprite(TFT_BLACK);
    canvas.setTextSize(1);
    canvas.setTextWrap(false);

    canvas.fillRect(0, 0, DISP_W, 14, 0x4000);
    canvas.setTextColor(TFT_YELLOW, 0x4000);
    canvas.setFont(&lgfx::fonts::efontCN_12);
    canvas.setCursor(3, 1);
    canvas.print("AT透传  [G0/ESC]=退出");
    canvas.setFont(&fonts::Font0);

    canvas.setTextColor(TFT_GREEN, TFT_BLACK);
    canvas.setTextWrap(true);
    canvas.setCursor(0, 14);
    {
      const int MAX_LINES = 8;
      String vis = rxBuf;
      int found = 0, pos = (int)vis.length();
      while (pos > 0) {
        pos--;
        if (vis[pos] == '\n') { found++; if (found >= MAX_LINES) { vis = vis.substring(pos + 1); break; } }
      }
      canvas.print(vis);
    }
    canvas.setTextWrap(false);

    canvas.fillRect(0, 109, DISP_W, 14, 0x2104);
    canvas.setTextColor(TFT_WHITE, 0x2104);
    canvas.setCursor(3, 112);
    String disp = "> " + cmdBuf;
    if ((int)disp.length() > 36) disp = ">" + disp.substring(disp.length() - 35);
    canvas.print(disp + "_");

    canvas.fillRect(0, DISP_H - 12, DISP_W, 12, 0x0008);
    canvas.setTextColor(TFT_DARKGREY, 0x0008);
    {
      int hy = DISP_H - 10;
      const char *ptL = "Ent=send  Del=bs";
      const char *ptR = "ESC=exit  USB-C";
      canvas.setCursor(3, hy);
      canvas.print(ptL);
      canvas.setCursor(DISP_W - canvas.textWidth(ptR) - 3, hy);
      canvas.print(ptR);
    }

    canvas.pushSprite(0, 0);
  };

  drawPT();

  while (true) {
    M5Cardputer.update();

    if (M5Cardputer.BtnA.wasPressed()) break;

    if (M5Cardputer.Keyboard.isChange() && M5Cardputer.Keyboard.isPressed()) {
      Keyboard_Class::KeysState ks = M5Cardputer.Keyboard.keysState();

      if (ks.enter) {
        String line = cmdBuf;
        cmdBuf = "";
        Serial2.println(line);
        Serial.println(line);
        rxBuf += "> " + line + "\n";
        redraw = true;
      }
      if (ks.del) {
        if (!cmdBuf.isEmpty()) { cmdBuf.remove(cmdBuf.length() - 1); redraw = true; }
      }
      bool exitPT = false;
      for (char c : ks.word) {
        if (c == '`') { exitPT = true; break; }
        cmdBuf += c;
        redraw = true;
      }
      if (exitPT) break;
    }

    while (Serial.available()) {
      char c = Serial.read();
      Serial2.write(c);
    }

    bool gotData = false;
    while (Serial2.available()) {
      char c = Serial2.read();
      Serial.write(c);
      if (c == '\r') continue;
      rxBuf += (c == '\n') ? '\n' : (c >= 32 && c < 127 ? c : '?');
      gotData = true;
    }

    if (gotData) {
      if ((int)rxBuf.length() > 1200) rxBuf = rxBuf.substring(rxBuf.length() - 900);
      redraw = true;
    }

    if (redraw) { drawPT(); redraw = false; }
    delay(20);
  }

  passthroughMode = false;
  dtuSleeping = false;
  statusLine = "Ready";
  drawMain();
}


// =============================================================================
// doShPost — SIM7080G HTTP body upload (POST method=3, PUT method=2)
// 调用前须先设置 SHAHEAD session 头 (SHCHEAD + SHAHEAD)
// AT+SHREQ="/path",<method>,<bodyLen> → 等 '>' → 写入 body → 等 +SHREQ 响应
// =============================================================================
String doShPost(String path, const uint8_t *body, int bodyLen, int &outCode, int method) {
  outCode = 0;
  logLine(String(method == 2 ? "PUT " : "POST") + path.substring(0, 14));

  // 短暂等待: SHCONN 返回 OK 后 TLS 状态可能还未完全就绪
  delay(200);

  Serial2.flush();
  while (Serial2.available()) Serial2.read();

  // 3-param form: SHAHEAD session 头由模组自动附加
  String cmd = "AT+SHREQ=\"" + path + "\"," + String(method) + "," + String(bodyLen);
  Serial.println("[SHREQ: " + cmd + "]");
  Serial2.println(cmd);

  // 等待 '>' 提示符 (15s)；检测到 ERROR 立即跳出
  unsigned long t0 = millis();
  bool gotPrompt = false;
  String preResp = "";
  while (millis() - t0 < 15000) {
    if (Serial2.available()) {
      char c = (char)Serial2.read();
      preResp += c;
      Serial.write(c);  // 调试: 透传到 USB Serial
      if (c == '>') { gotPrompt = true; break; }
      if (preResp.endsWith("ERROR\r") || preResp.endsWith("ERROR\n")) break;
    }
    delay(1);
  }
  if (!gotPrompt) {
    // 打印完整原始响应供诊断
    Serial.printf("\n[POST timeout/err preResp len=%d]\n", preResp.length());
    for (int i = 0; i < (int)preResp.length(); i++) {
      uint8_t b = (uint8_t)preResp[i];
      if (b >= 0x20 && b < 0x7F) Serial.write(b);
      else Serial.printf("<%02X>", b);
    }
    Serial.println();
    logLine("SHREQ! no prompt");
    return "";
  }

  // 写入 body
  Serial2.write(body, bodyLen);
  Serial2.flush();

  // 等待 +SHREQ: 响应 (30s)
  String ret = "";
  t0 = millis();
  while (millis() - t0 < 30000) {
    if (Serial2.available()) {
      char c = Serial2.read();
      if (c == '\r' || c == '\n') c = '|';
      ret += c;
      while (ret.indexOf("||") >= 0) ret.replace("||", "|");
      if (ret.indexOf("+SHREQ") != -1 && ret.endsWith("|")) break;
    }
    delay(1);
  }
  Serial.printf("doShPost resp=[%s]\n", ret.c_str());

  // 解析: +SHREQ: "POST",<code>,<len> / "PUT",<code>,<len> / <num>,<code>,<len>
  // 直接定位第一个逗号后的状态码, 与 method 无关
  int ci = ret.indexOf("+SHREQ:");
  if (ci < 0) { logLine("no SHREQ resp"); return ""; }
  int comma1 = ret.indexOf(",", ci + 7);       // 跳过方法名/编号
  if (comma1 < 0) { logLine("SHREQ parse err"); return ""; }

  String ac = ret.substring(comma1 + 1);
  outCode   = ac.substring(0, ac.indexOf(",")).toInt();
  int ls    = ac.indexOf(",") + 1;
  int le    = ac.lastIndexOf("|");
  if (le <= ls) le = ac.length();
  String lenStr = ac.substring(ls, le);
  lenStr.trim();
  int blen = lenStr.toInt();
  logLine("HTTP " + String(outCode) + " len=" + lenStr);

  if (outCode < 200 || outCode >= 300 || blen == 0) return "";

  ret = SendATCommand("AT+SHREAD=0," + String(blen), 10000);
  int hdrPos  = ret.indexOf("+SHREAD:");
  int pipePos = (hdrPos >= 0) ? ret.indexOf("|", hdrPos + 8) : -1;
  int start   = (pipePos >= 0) ? pipePos + 1 : -1;
  if (start < 0 || (int)ret.length() <= start) { logLine("POST SHREAD fail"); return ""; }

  String rbody = ret.substring(start, start + min(blen, (int)ret.length() - start));
  Serial.printf("doShPost body=[%s]\n", rbody.c_str());
  return rbody;
}


// =============================================================================
// jsonUnescape — 将 JSON 字符串里的 \uXXXX 转义解码为 UTF-8, 同时处理 \n \t \" \\
// 输入: JSON value 内容 (不含首尾引号), 例如 "hello世界\n"
// 输出: UTF-8 字符串
// =============================================================================
String jsonUnescape(const String &s) {
  String out;
  out.reserve(s.length());
  int len = (int)s.length();
  for (int i = 0; i < len; ) {
    if (s[i] != '\\' || i + 1 >= len) {
      out += s[i++];
      continue;
    }
    char esc = s[i + 1];
    if (esc == 'u' && i + 5 < len) {
      // \uXXXX → UTF-8
      char hex[5] = { s[i+2], s[i+3], s[i+4], s[i+5], '\0' };
      uint16_t cp = (uint16_t)strtol(hex, nullptr, 16);
      if (cp < 0x80) {
        out += (char)cp;
      } else if (cp < 0x800) {
        out += (char)(0xC0 | (cp >> 6));
        out += (char)(0x80 | (cp & 0x3F));
      } else {
        out += (char)(0xE0 | (cp >> 12));
        out += (char)(0x80 | ((cp >> 6) & 0x3F));
        out += (char)(0x80 | (cp & 0x3F));
      }
      i += 6;
    } else {
      switch (esc) {
        case 'n':  out += '\n'; break;
        case 't':  out += '\t'; break;
        case 'r':  out += '\r'; break;
        case '"':  out += '"';  break;
        case '\\': out += '\\'; break;
        default:   out += '\\'; out += esc; break;
      }
      i += 2;
    }
  }
  return out;
}


