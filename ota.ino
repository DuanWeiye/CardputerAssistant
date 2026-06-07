// ==========================================================================
// ota.ino — OTA 固件更新
// (与 Cardputer_CatM.ino 同目录, Arduino 自动拼接为同一编译单元)
// ==========================================================================

// =============================================================================
// drawOtaProgress — OTA 进行中全屏覆盖显示
// 内容区 y=29..134 (高105): 上半 y=29..81 显示状态, 下半 y=82..134 显示进度条
// =============================================================================
void drawOtaProgress() {
  canvas.fillSprite(TFT_BLACK);
  canvas.setTextSize(1);
  canvas.setTextWrap(false);

  drawStdHeader("固件更新");

  if (otaAwaitingConfirm) {
    // ── 版本确认界面 ──
    canvas.setFont(&lgfx::fonts::efontCN_16);
    canvas.setTextColor(TFT_WHITE, TFT_BLACK);
    canvas.setCursor(4, 32);
    canvas.print("发现新版本:");

    char buf[40];
    snprintf(buf, sizeof(buf), "当前:  v" FIRMWARE_VERSION);
    canvas.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
    canvas.setCursor(4, 52);
    canvas.print(buf);

    snprintf(buf, sizeof(buf), "最新:  v%s", otaNewVer.c_str());
    canvas.setTextColor(TFT_YELLOW, TFT_BLACK);
    canvas.setCursor(4, 70);
    canvas.print(buf);

    snprintf(buf, sizeof(buf), "大小: %.2f MB", (float)otaTotal / 1048576.0f);
    canvas.setTextColor(TFT_DARKGREY, TFT_BLACK);
    canvas.setCursor(4, 88);
    canvas.print(buf);

    const char *hint = "[Y]更新  [其他]取消";
    canvas.setTextColor(TFT_GREEN, TFT_BLACK);
    canvas.setCursor((DISP_W - canvas.textWidth(hint)) / 2, 112);
    canvas.print(hint);
    canvas.setFont(&fonts::Font0);
  } else {
    // ── 下载进度界面 ──
    // 上半 (y=29..81, 高52): 状态文字居中
    canvas.setFont(&lgfx::fonts::efontCN_16);
    canvas.setTextColor(TFT_WHITE, TFT_BLACK);
    int sw = canvas.textWidth(otaStatus.c_str());
    canvas.setCursor((DISP_W - sw) / 2, 47);
    canvas.print(otaStatus);
    canvas.setFont(&fonts::Font0);

    // 下半 (y=82..134, 高52): 进度条居中
    if (otaTotal > 0) {
      float pct  = constrain((float)otaTransferred / otaTotal, 0.0f, 1.0f);
      int   bw   = DISP_W - 16;
      int   bary = 102;  // 82 + (52-12)/2 = 102
      canvas.drawRect(8, bary, bw, 12, TFT_DARKGREY);
      int fill = (int)((bw - 2) * pct);
      if (fill > 0) canvas.fillRect(9, bary + 1, fill, 10, TFT_GREEN);

      char info[40];
      snprintf(info, sizeof(info), "%.2f / %.2f MB  %.0f%%",
               otaTransferred / 1048576.0f, otaTotal / 1048576.0f, pct * 100);
      canvas.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
      canvas.setCursor((DISP_W - canvas.textWidth(info)) / 2, 119);
      canvas.print(info);
    }
  }

  canvas.pushSprite(0, 0);
}


// =============================================================================
// readOtaChunk — 直接从 Serial2 读取二进制块 (绕过 SendATCommand 的 \r\n→| 替换)
// 调用前 AT+SHREQ 已完成, 此函数发送 AT+SHREAD=0,len 并读取原始字节
// =============================================================================
bool readOtaChunk(uint8_t *buf, int expectedLen, unsigned long timeoutMs) {
  unsigned long deadline = millis() + timeoutMs;

  // 先排空 RX 缓冲区残留字节 (SHREQ 响应末尾可能留有 \n)
  while (Serial2.available()) Serial2.read();

  Serial2.print("AT+SHREAD=0,");
  Serial2.print(expectedLen);
  Serial2.print("\r\n");
  Serial2.flush();
  Serial.printf("readOtaChunk: sent SHREAD len=%d\n", expectedLen);

  // 等待 "+SHREAD: <len>\r\n"
  String hdr = "";
  bool   foundHdr = false;
  while (millis() < deadline && !foundHdr) {
    if (Serial2.available()) {
      char c = (char)Serial2.read();
      hdr += c;
      if (hdr.length() > 256) {
        Serial.printf("readOtaChunk: hdr overflow [%s]\n", hdr.substring(0, 80).c_str());
        return false;
      }
      if (hdr.indexOf("+SHREAD:") >= 0 && c == '\n') foundHdr = true;
    }
  }
  if (!foundHdr) {
    Serial.printf("readOtaChunk: timeout, hdr=[%s]\n", hdr.substring(0, 80).c_str());
    return false;
  }

  // 读取 expectedLen 字节原始二进制
  int received = 0;
  while (received < expectedLen && millis() < deadline) {
    if (Serial2.available()) {
      buf[received++] = (uint8_t)Serial2.read();
    }
  }

  Serial.printf("readOtaChunk: received %d/%d bytes\n", received, expectedLen);

  // 读到 \r\nOK 终止符即结束, 避免固定等待 300ms
  {
    unsigned long drainEnd = millis() + 300;
    char w[4] = {};  // 滑动窗口
    while (millis() < drainEnd) {
      if (Serial2.available()) {
        w[0] = w[1]; w[1] = w[2]; w[2] = w[3];
        w[3] = (char)Serial2.read();
        if (w[0] == '\r' && w[1] == '\n' && w[2] == 'O' && w[3] == 'K') break;
      }
    }
  }

  return received == expectedLen;
}


// =============================================================================
// performOTA — 在 TaskDTU 里调用, HTTP Range 分块下载写入 OTA 分区
// version.txt 格式: "版本号 字节数"  例: "1.1 983040"
// =============================================================================
void performOTA() {
  otaRunning     = true;
  otaTransferred = 0;
  otaTotal       = 0;
  otaStatus      = "连接中...";
  logLine("=== OTA start ===");

  SendATCommand("AT+SHDISC", 3000);
  vTaskDelay(500);

  SendATCommand("AT+SHCONF=\"URL\",\"" + String(SERVER_BASE) + "\"", 5000);
  SendATCommand("AT+SHCONF=\"HEADERLEN\",350", 5000);

  SendATCommand("AT+SHCONF=\"BODYLEN\"," + String(OTA_CHUNK_SIZE), 5000);

  SendATCommand("AT+CSSLCFG=\"ignorertctime\",1,1",          3000);
  SendATCommand("AT+CSSLCFG=\"sslversion\",1,3",              3000);
  SendATCommand("AT+CSSLCFG=\"sni\",1,\"" SERVER_SSL_HOST "\"", 3000);
  SendATCommand("AT+SHSSL=1,\"\"", 3000);

  String ret = SendATCommand("AT+SHCONN", 10000);
  if (ret.indexOf("|OK|") == -1) {
    otaStatus = "连接失败";
    vTaskDelay(3000); otaRunning = false; return;
  }

  // ── 读 version.txt ──
  otaStatus = "检查版本...";
  SendATCommand("AT+SHCHEAD", 2000);
  int code = 0;
  String verBody = doShGet(PATH_OTA_VER, code);
  if (code != 200 || verBody.isEmpty()) {
    SendATCommand("AT+SHDISC", 3000);
    otaStatus = "版本检查失败";
    vTaskDelay(3000); otaRunning = false; return;
  }

  verBody.trim();
  int      spaceIdx = verBody.indexOf(' ');
  String   svrVer   = (spaceIdx > 0) ? verBody.substring(0, spaceIdx) : verBody;
  uint32_t fileSize = (spaceIdx > 0) ? (uint32_t)verBody.substring(spaceIdx + 1).toInt() : 0;
  svrVer.trim();

  logLine("OTA svr=" + svrVer + " sz=" + String(fileSize));

  if (svrVer == FIRMWARE_VERSION) {
    SendATCommand("AT+SHDISC", 3000);
    otaStatus = "已是最新 v" FIRMWARE_VERSION;
    vTaskDelay(3000); otaRunning = false; return;
  }
  if (fileSize < 65536 || fileSize > 1310720UL) {  // default分区 OTA slot = 1.25MB
    SendATCommand("AT+SHDISC", 3000);
    otaStatus = "大小异常: " + String(fileSize);
    vTaskDelay(3000); otaRunning = false; return;
  }

  otaTotal  = fileSize;
  otaNewVer = svrVer;

  // ── 用户确认 (超时30s自动取消) ──
  otaAwaitingConfirm = true;
  otaConfirmResult   = -1;
  unsigned long confT0 = millis();
  while (otaConfirmResult == -1 && millis() - confT0 < 30000) {
    vTaskDelay(100);
  }
  otaAwaitingConfirm = false;

  if (otaConfirmResult != 1) {
    SendATCommand("AT+SHDISC", 3000);
    otaStatus = "已取消";
    logLine("OTA cancelled");
    vTaskDelay(2000); otaRunning = false; return;
  }

  if (!Update.begin(fileSize, U_FLASH)) {
    SendATCommand("AT+SHDISC", 3000);
    otaStatus = "写入初始化失败";
    vTaskDelay(3000); otaRunning = false; return;
  }

  // ── 重连 (用户确认等待期间连接可能已超时) ──
  otaStatus = "重连中...";
  SendATCommand("AT+SHDISC", 3000);
  vTaskDelay(500);
  SendATCommand("AT+CSSLCFG=\"ignorertctime\",1,1",          3000);
  SendATCommand("AT+CSSLCFG=\"sslversion\",1,3",              3000);
  SendATCommand("AT+CSSLCFG=\"sni\",1,\"" SERVER_SSL_HOST "\"", 3000);
  SendATCommand("AT+SHSSL=1,\"\"", 3000);
  ret = SendATCommand("AT+SHCONN", 10000);
  if (ret.indexOf("|OK|") == -1) {
    Update.abort();
    otaStatus = "重连失败";
    vTaskDelay(3000); otaRunning = false; return;
  }

  // ── 分块下载 (用 ?offset=N&len=M 代替 Range Header, 服务器返回 200) ──
  uint32_t offset = 0;
  bool     failed = false;

  while (offset < fileSize && !failed) {
    int chunkLen = (int)min((uint32_t)OTA_CHUNK_SIZE, fileSize - offset);

    char pathBuf[80];
    snprintf(pathBuf, sizeof(pathBuf), "%s?offset=%u&len=%u",
             PATH_OTA_BIN, (unsigned)offset, (unsigned)chunkLen);

    // 每块最多重试5次 (含重连), 应对网络抖动和连接被服务器关闭
    bool chunkOk = false;
    for (int attempt = 0; attempt < 5 && !chunkOk && !failed; attempt++) {
      if (attempt > 0) {
        otaStatus = "重试 " + String(attempt) + " @" + String(offset / 1024) + "KB";
        logLine("chunk retry " + String(attempt));
        SendATCommand("AT+SHDISC", 3000);
        vTaskDelay(1500);
        SendATCommand("AT+CSSLCFG=\"ignorertctime\",1,1",          3000);
        SendATCommand("AT+CSSLCFG=\"sslversion\",1,3",              3000);
        SendATCommand("AT+CSSLCFG=\"sni\",1,\"" SERVER_SSL_HOST "\"", 3000);
        SendATCommand("AT+SHSSL=1,\"\"", 3000);
        ret = SendATCommand("AT+SHCONN", 10000);
        if (ret.indexOf("|OK|") == -1) {
          failed = true; otaStatus = "重连失败"; break;
        }
      }

      otaStatus = String("DL ") + String(offset / 1024) + "/" + String(fileSize / 1024) + "KB";
      SendATCommand("AT+SHCHEAD", 2000);
      ret = SendATCommand(String("AT+SHREQ=\"") + String(pathBuf) + "\",1", 10000);

      int ci = ret.indexOf("\"GET\",");
      if (ci < 0) continue;  // SHREQ 无响应 → 重连重试

      String ac       = ret.substring(ci + 6);
      int    respCode = ac.substring(0, ac.indexOf(",")).toInt();
      if (respCode != 200) {
        failed = true; otaStatus = "HTTP " + String(respCode); break;
      }

      if (!readOtaChunk(otaBuf, chunkLen, 20000)) continue;  // 读取不完整 → 重连重试

      if (Update.write(otaBuf, chunkLen) != (size_t)chunkLen) {
        failed = true; otaStatus = "写入失败"; break;
      }

      chunkOk = true;
    }

    if (!chunkOk && !failed) {
      failed = true;
      otaStatus = "块失败 @" + String(offset / 1024) + "KB";
    }
    if (!failed) {
      otaTransferred = offset + chunkLen;
      offset        += chunkLen;
    }
  }

  SendATCommand("AT+SHDISC", 5000);

  if (failed) {
    Update.abort();
    logLine("OTA fail: " + otaStatus);
    vTaskDelay(5000);
    otaRunning = false;
    return;
  }

  otaStatus = "校验中...";
  if (Update.end(true)) {
    logLine("OTA OK, rebooting");
    otaStatus = "完成！重启中...";
    vTaskDelay(2000);
    ESP.restart();
  } else {
    otaStatus = "校验失败";
    vTaskDelay(5000);
    otaRunning = false;
  }
}


