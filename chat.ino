// ==========================================================================
// chat.ino — Chat 对话页 + 离线拼音 IME
// (与 Cardputer_CatM.ino 同目录, Arduino 自动拼接为同一编译单元)
// ==========================================================================

// 二分查找精确音节, 命中返回候选区间 [off, off+cnt)
static bool imeLookup(const String &syl, uint16_t &off, uint8_t &cnt) {
  int lo = 0, hi = PY_SYL_COUNT - 1;
  while (lo <= hi) {
    int mid = (lo + hi) >> 1;
    int cmp = strcmp(syl.c_str(), PY_SYL[mid]);
    if (cmp == 0) { off = PY_OFF[mid]; cnt = PY_CNT[mid]; return true; }
    if (cmp < 0) hi = mid - 1; else lo = mid + 1;
  }
  return false;
}


// BMP 码点编码为 UTF-8 追加到 String
static void appendUtf8(String &s, uint16_t cp) {
  if (cp < 0x80) s += (char)cp;
  else if (cp < 0x800) { s += (char)(0xC0 | (cp >> 6)); s += (char)(0x80 | (cp & 0x3F)); }
  else { s += (char)(0xE0 | (cp >> 12)); s += (char)(0x80 | ((cp >> 6) & 0x3F)); s += (char)(0x80 | (cp & 0x3F)); }
}


// =============================================================================
// chatConnect — 建立 HTTPS 会话 (供 chatSubmit/chatPoll 调用)
// =============================================================================
bool chatConnect() {
  String ret;
  SendATCommand("AT+SHDISC", 3000);
  vTaskDelay(300);

  ret = SendATCommand("AT+SHCONF=\"URL\",\"" + String(SERVER_BASE) + "\"", 5000);
  if (ret.indexOf("|OK|") == -1) { logLine("Chat: URL fail"); return false; }
  SendATCommand("AT+SHCONF=\"BODYLEN\"," + String(CHAT_BODYLEN), 5000);
  SendATCommand("AT+SHCONF=\"HEADERLEN\",350", 5000);
  SendATCommand("AT+CSSLCFG=\"ignorertctime\",1,1",          3000);
  SendATCommand("AT+CSSLCFG=\"sslversion\",1,3",              3000);
  SendATCommand("AT+CSSLCFG=\"sni\",1,\"" SERVER_SSL_HOST "\"", 3000);
  SendATCommand("AT+SHSSL=1,\"\"", 3000);

  ret = SendATCommand("AT+SHCONN", 10000);
  if (ret.indexOf("|OK|") == -1) { logLine("Chat: conn fail"); return false; }
  return true;
}


// Base64 编码: 必须用它来传中文。 AT+SHAHEAD 头值无法直传 UTF-8 高位字节
// (AT 经路削 bit7, "你好"→"d= e%="), 编码后全是 ASCII, 不被削位也不含引号/换行。
// 选 base64 而非百分号编码: 中文膨胀仅 1.33x (vs 3x), HEADERLEN 上限 350 下余量更大。
// 服务器侧 base64.b64decode(...).decode('utf-8') 还原。
String base64Encode(const String &in) {
  static const char *t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  String out; int len = in.length();
  out.reserve((len + 2) / 3 * 4);
  for (int i = 0; i < len; i += 3) {
    int rem = len - i;
    uint32_t b0 = (uint8_t)in[i];
    uint32_t b1 = (rem > 1) ? (uint8_t)in[i + 1] : 0;
    uint32_t b2 = (rem > 2) ? (uint8_t)in[i + 2] : 0;
    uint32_t triple = (b0 << 16) | (b1 << 8) | b2;
    out += t[(triple >> 18) & 0x3F];
    out += t[(triple >> 12) & 0x3F];
    out += (rem > 1) ? t[(triple >> 6) & 0x3F] : '=';
    out += (rem > 2) ? t[triple & 0x3F] : '=';
  }
  return out;
}


// =============================================================================
// chatSubmit — POST task 到 agent (在 TaskDTU 中调用)
// =============================================================================
void chatSubmit() {
  logLine("chatSubmit");
  statusLine = "Chat: connect...";

  if (!chatConnect()) {
    chatDisplay = "连接失败";
    chatState   = CHAT_ERROR;
    return;
  }

  // SIM7080G HTTPS POST 不可用; 改用 GET + X-Chat-Message 头 → agent 直连(带记忆)
  // base64 编码: 中文 UTF-8 必须编码后传 (否则 AT 经路削 bit7, "你好"→"d= e%="), 服务器 b64decode 还原
  String msg = base64Encode(chatInput);

  SendATCommand("AT+SHCHEAD", 2000);
  SendATCommand("AT+SHAHEAD=\"Authorization\",\"Bearer " AGENT_API_KEY "\"", 3000);
  SendATCommand("AT+SHAHEAD=\"X-Chat-Message\",\"" + msg + "\"", 3000);

  int    outCode = 0;
  String resp    = doShGet(PATH_AGENT_CHAT_SUBMIT, outCode);
  SendATCommand("AT+SHDISC", 3000);

  if (outCode < 200 || outCode >= 300) {
    chatDisplay = "提交失败 " + String(outCode);
    chatState   = CHAT_ERROR;
    return;
  }

  resp.replace("|", "");
  int ri = resp.indexOf("\"run_id\":\"");
  if (ri < 0) { chatDisplay = "无run_id"; chatState = CHAT_ERROR; return; }
  int rs = ri + 10;
  int re = resp.indexOf("\"", rs);
  if (re <= rs)  { chatDisplay = "run_id错误"; chatState = CHAT_ERROR; return; }

  chatRunId      = resp.substring(rs, re);
  chatInput      = "";
  chatState      = CHAT_POLLING;
  chatPollNext   = (uint32_t)millis() + 5000;
  chatThinkStart = (uint32_t)millis();
  chatDisplay    = "思考中...";
  statusLine     = "Chat: polling...";
  logLine("runId=" + chatRunId.substring(0, 8));
}


// =============================================================================
// chatPoll — 轮询 agent result (在 TaskDTU 中调用)
// =============================================================================
void chatPoll() {
  if ((uint32_t)millis() - chatThinkStart > 90000) {
    chatDisplay = "超时（90s）";
    chatState   = CHAT_ERROR;
    return;
  }

  logLine("chatPoll");
  if (!chatConnect()) {
    chatPollNext = (uint32_t)millis() + 5000;
    return;
  }

  SendATCommand("AT+SHCHEAD", 2000);
  SendATCommand("AT+SHAHEAD=\"Authorization\",\"Bearer " AGENT_API_KEY "\"", 3000);

  int    outCode = 0;
  String resp    = doShGet(PATH_AGENT_RESULT + chatRunId, outCode);
  SendATCommand("AT+SHDISC", 3000);

  if (outCode != 200) {
    chatPollNext = (uint32_t)millis() + 5000;
    return;
  }

  resp.replace("|", "");
  if (resp.indexOf("\"success\"") >= 0) {
    int ri = resp.indexOf("\"result\":\"");
    if (ri >= 0) {
      int rs = ri + 10;
      int re = resp.indexOf("\"", rs);
      if (re > rs) {
        chatDisplay = jsonUnescape(resp.substring(rs, re));
        // UTF-8 安全截断: 最多保留末尾 300 字节, 不切断多字节序列
        if ((int)chatDisplay.length() > 300) {
          int cut = (int)chatDisplay.length() - 300;
          // 跳过 continuation bytes (0x80..0xBF) 确保 cut 落在字符边界
          while (cut < (int)chatDisplay.length() && ((uint8_t)chatDisplay[cut] & 0xC0) == 0x80)
            cut++;
          chatDisplay = chatDisplay.substring(cut);
        }
      }
    }
    chatState = CHAT_DONE;
    statusLine = "Chat OK";
    logLine("Chat done");
  } else if (resp.indexOf("\"error\"")  >= 0 ||
             resp.indexOf("\"failed\"") >= 0) {
    chatDisplay = "Agent 错误";
    chatState   = CHAT_ERROR;
  } else {
    chatPollNext = (uint32_t)millis() + 5000;
    logLine("Chat: running");
  }
}


// =============================================================================
// drawChatContent — Chat 页面 (Page 5) 内容区渲染
// 布局: y=29..115 回复区 / y=116 分隔线 / y=117..134 输入行
// =============================================================================
void drawChatContent() {
  canvas.setTextSize(1);
  canvas.setTextWrap(false);

  // ── 拼音候选栏 (CN 模式且有拼音待定时, 画在输入行上方) ──
  if (chatInputMode && chatCN && pyBuf.length()) {
    canvas.setFont(&lgfx::fonts::efontCN_12);
    canvas.fillRect(0, 100, DISP_W, 15, TFT_BLACK);
    canvas.drawLine(0, 100, DISP_W, 100, (uint16_t)0x2104);
    uint16_t o; uint8_t n;
    if (imeLookup(pyBuf, o, n)) {
      int totalPages = (n + IME_PAGE - 1) / IME_PAGE;
      int base = pyPage * IME_PAGE, x = 2;
      // 多页时右侧留出页码位置
      int rightLimit = (totalPages > 1) ? DISP_W - 34 : DISP_W - 4;
      for (int i = 0; i < IME_PAGE && base + i < n; i++) {
        char num[3]; snprintf(num, sizeof(num), "%d", i + 1);
        canvas.setTextColor(TFT_ORANGE, TFT_BLACK);
        canvas.setCursor(x, 102); canvas.print(num); x += canvas.textWidth(num);
        String hz = ""; appendUtf8(hz, PY_CHARS[o + base + i]);
        canvas.setTextColor(TFT_WHITE, TFT_BLACK);
        canvas.setCursor(x, 102); canvas.print(hz); x += canvas.textWidth(hz) + 6;
        if (x > rightLimit) break;
      }
      if (totalPages > 1) {                    // 页码 + 方向 (-/= 翻页)
        char pg[12];
        snprintf(pg, sizeof(pg), "%s%d/%d%s",
                 pyPage > 0 ? "<" : " ", pyPage + 1, totalPages,
                 (pyPage + 1) < totalPages ? ">" : " ");
        canvas.setTextColor(TFT_DARKGREY, TFT_BLACK);
        int w = canvas.textWidth(pg);
        canvas.setCursor(DISP_W - w - 1, 102); canvas.print(pg);
      }
    } else {
      canvas.setTextColor(TFT_DARKGREY, TFT_BLACK);
      canvas.setCursor(2, 102); canvas.print("无候选");
    }
  }

  // ── 输入行 (固定在底部) ──
  canvas.fillRect(0, 116, DISP_W, DISP_H - 116, (uint16_t)0x1082);
  canvas.drawLine(0, 116, DISP_W, 116, TFT_DARKGREY);
  canvas.setFont(&lgfx::fonts::efontCN_12);
  canvas.setCursor(2, 119);
  if (!chatInputMode) {
    canvas.setTextColor((uint16_t)0x4208, (uint16_t)0x1082);
    canvas.print("[Enter] 开始输入");
  } else {
    // 模式标签 中/EN
    canvas.setTextColor(chatCN ? TFT_CYAN : TFT_DARKGREY, (uint16_t)0x1082);
    const char *tag = chatCN ? "\xE4\xB8\xAD" : "EN";   // "中"
    canvas.print(tag);
    int x0 = 2 + canvas.textWidth(tag) + 4;
    // 已上屏文本 (可能含中文); 从头部按 UTF-8 整字截断, 保尾部可见
    String full = chatInput;
    String tail = pyBuf + "_";
    int avail = DISP_W - x0 - 2;
    while (canvas.textWidth((full + tail).c_str()) > avail && full.length() > 0) {
      int k = 1; while (k < (int)full.length() && ((uint8_t)full[k] & 0xC0) == 0x80) k++;
      full.remove(0, k);
    }
    canvas.setCursor(x0, 119);
    canvas.setTextColor(TFT_WHITE, (uint16_t)0x1082);   canvas.print(full);
    canvas.setTextColor(TFT_YELLOW, (uint16_t)0x1082);  canvas.print(pyBuf);   // 组合拼音
    canvas.setTextColor(TFT_WHITE, (uint16_t)0x1082);   canvas.print("_");
  }

  // ── 回复区 ──
  canvas.setTextWrap(true);
  canvas.setFont(&lgfx::fonts::efontCN_16);

  switch (chatState) {
    case CHAT_IDLE:
      if (chatDisplay.isEmpty()) {
        canvas.setTextColor((uint16_t)0x4208, TFT_BLACK);
        canvas.setCursor(2, 45);
        canvas.print(chatInputMode ? "输入消息按Enter发送" : "按Enter开始输入对话");
        canvas.setCursor(2, 63);
        canvas.print(chatInputMode ? "opt切换中英  ESC退出" : "左右键切换页面");
      } else {
        canvas.setTextColor(TFT_DARKGREY, TFT_BLACK);
        canvas.setCursor(2, 30);
        canvas.print(chatDisplay.c_str());
      }
      break;

    case CHAT_SUBMIT: {
      canvas.setTextWrap(false);
      canvas.setTextColor(TFT_YELLOW, TFT_BLACK);
      const char *s = "提交中...";
      canvas.setCursor((DISP_W - canvas.textWidth(s)) / 2, 64);
      canvas.print(s);
      break;
    }

    case CHAT_POLLING:
      {
        uint32_t sec = ((uint32_t)millis() - chatThinkStart) / 1000;
        char buf[32];
        snprintf(buf, sizeof(buf), "思考中... %us", (unsigned)sec);
        canvas.setTextWrap(false);
        canvas.setTextColor(TFT_YELLOW, TFT_BLACK);
        canvas.setCursor((DISP_W - canvas.textWidth(buf)) / 2, 64);
        canvas.print(buf);
      }
      break;

    case CHAT_DONE:
      {
        canvas.setTextColor(TFT_WHITE, TFT_BLACK);
        canvas.setCursor(2, 30);
        String vis = chatDisplay;
        if ((int)vis.length() > 200) {
          int cut = (int)vis.length() - 200;
          while (cut < (int)vis.length() && ((uint8_t)vis[cut] & 0xC0) == 0x80) cut++;
          vis = vis.substring(cut);
        }
        canvas.print(vis.c_str());
      }
      break;

    case CHAT_ERROR:
      canvas.setTextColor(TFT_RED, TFT_BLACK);
      canvas.setCursor(2, 45);
      canvas.print(chatDisplay.isEmpty() ? "错误" : chatDisplay.c_str());
      canvas.setFont(&fonts::Font0);
      canvas.setTextWrap(false);
      canvas.setTextColor((uint16_t)0x4208, TFT_BLACK);
      canvas.setCursor(2, 90);
      canvas.print("Enter重试  ESC 清除");
      break;
  }

  canvas.setFont(&fonts::Font0);
  canvas.setTextWrap(false);
}


