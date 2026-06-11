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


// ── CJK 混排绘制 ─────────────────────────────────────────────────────────
// efontCN(简体)缺日本汉字/长音符, efontJA 缺简体字, 二者汉字区码点互补不重叠。
// 故逐字符 fallback: 该码点 CN 有就用 CN, 没有再用 JA。CN/JA 都没有的(典型是 emoji)
// 由 cjkSanitize 预处理成 [表情] 文字占位(连续的合并为一个), 不再画成豆腐块。
// 解码一个 UTF-8 码点并前进 *pp; 末尾返回 0。遇非法/截断(续字节非 10xxxxxx)即停, 不越界。
static uint32_t utf8Next(const char **pp) {
  const uint8_t *p = (const uint8_t *)*pp;
  uint8_t c = p[0];
  if (c == 0) return 0;
  uint32_t cp; int need;
  if      (c < 0x80)          { *pp = (const char *)(p + 1); return c; }
  else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; need = 1; }
  else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; need = 2; }
  else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; need = 3; }
  else                         { *pp = (const char *)(p + 1); return c; }  // 非法首字节, 容错
  int i = 1;
  for (; i <= need; i++) {
    uint8_t cc = p[i];
    if ((cc & 0xC0) != 0x80) break;        // 含 \0/非续字节 → 截断, 停止避免越界
    cp = (cp << 6) | (cc & 0x3F);
  }
  *pp = (const char *)(p + i);
  return cp;
}

// 把码点编码为 UTF-8 短串(out 至少 5 字节, 写入结尾 \0)。返回字节数。
static int utf8Encode(uint32_t cp, char *out) {
  int n = 0;
  if      (cp < 0x80)    { out[n++] = cp; }
  else if (cp < 0x800)   { out[n++] = 0xC0 | (cp >> 6);  out[n++] = 0x80 | (cp & 0x3F); }
  else if (cp < 0x10000) { out[n++] = 0xE0 | (cp >> 12); out[n++] = 0x80 | ((cp >> 6) & 0x3F); out[n++] = 0x80 | (cp & 0x3F); }
  else                   { out[n++] = 0xF0 | (cp >> 18); out[n++] = 0x80 | ((cp >> 12) & 0x3F); out[n++] = 0x80 | ((cp >> 6) & 0x3F); out[n++] = 0x80 | (cp & 0x3F); }
  out[n] = 0;
  return n;
}

// 常见 emoji → 中文短名映射表(命中显具体名, 未收录兜底 [表情])。
// 全表 ~1KB flash, 可忽略。多个码点可映射到同一名字(各种心 → [爱心])。
struct EmojiName { uint32_t cp; const char *name; };
static const EmojiName EMOJI_NAMES[] = {
  // —— 表情脸 ——
  {0x1F600, "[笑]"},   {0x1F601, "[笑]"},   {0x1F603, "[笑]"},   {0x1F604, "[笑]"},
  {0x1F606, "[大笑]"}, {0x1F602, "[笑哭]"}, {0x1F923, "[笑哭]"}, {0x1F605, "[苦笑]"},
  {0x1F609, "[眨眼]"}, {0x1F60A, "[微笑]"}, {0x1F642, "[微笑]"}, {0x1F60B, "[馋]"},
  {0x1F924, "[馋]"},   {0x1F60D, "[爱慕]"}, {0x1F970, "[爱慕]"}, {0x1F618, "[飞吻]"},
  {0x1F617, "[亲]"},   {0x1F61A, "[亲]"},   {0x1F60E, "[酷]"},   {0x1F60F, "[得意]"},
  {0x1F61C, "[吐舌]"}, {0x1F61D, "[吐舌]"}, {0x1F92A, "[搞怪]"}, {0x1F643, "[调皮]"},
  {0x1F914, "[思考]"}, {0x1F928, "[疑惑]"}, {0x1F910, "[闭嘴]"}, {0x1F92D, "[偷笑]"},
  {0x1F917, "[抱抱]"}, {0x1F612, "[无语]"}, {0x1F636, "[无语]"}, {0x1F644, "[翻白眼]"},
  {0x1F614, "[失落]"}, {0x1F60C, "[安心]"}, {0x1F622, "[哭]"},   {0x1F62D, "[大哭]"},
  {0x1F97A, "[可怜]"}, {0x1F620, "[怒]"},   {0x1F621, "[怒]"},   {0x1F624, "[哼]"},
  {0x1F628, "[怕]"},   {0x1F631, "[惊恐]"}, {0x1F62E, "[惊]"},   {0x1F633, "[脸红]"},
  {0x1F634, "[睡]"},   {0x1F62A, "[困]"},   {0x1F971, "[困]"},   {0x1F629, "[累]"},
  {0x1F974, "[晕]"},   {0x1F973, "[庆祝]"}, {0x1F607, "[天使]"}, {0x1F608, "[坏笑]"},
  {0x1F47B, "[鬼]"},   {0x1F480, "[骷髅]"}, {0x1F921, "[小丑]"}, {0x1F4A9, "[便便]"},
  {0x1F440, "[看]"},   {0x1F648, "[捂眼]"}, {0x1F64A, "[捂嘴]"},
  // —— 手势 ——
  {0x1F44D, "[赞]"},   {0x1F44E, "[踩]"},   {0x1F44C, "[OK]"},   {0x1F44F, "[鼓掌]"},
  {0x1F64F, "[拜托]"}, {0x1F4AA, "[加油]"}, {0x1F44B, "[挥手]"}, {0x1F91D, "[握手]"},
  {0x1F91F, "[比心]"}, {0x270C,  "[胜利]"}, {0x270A,  "[拳]"},   {0x1F44A, "[拳]"},
  // —— 心 / 符号 ——
  {0x2764,  "[爱心]"}, {0x1F496, "[爱心]"}, {0x1F497, "[爱心]"}, {0x1F493, "[爱心]"},
  {0x1F495, "[爱心]"}, {0x1F499, "[爱心]"}, {0x1F49B, "[爱心]"}, {0x1F49C, "[爱心]"},
  {0x1F49A, "[爱心]"}, {0x1F90D, "[爱心]"}, {0x1F5A4, "[爱心]"}, {0x1F494, "[心碎]"},
  {0x1F525, "[火]"},   {0x2B50,  "[星]"},   {0x1F31F, "[星]"},   {0x2728,  "[闪]"},
  {0x1F4AF, "[满分]"}, {0x1F4A5, "[爆]"},   {0x1F4A4, "[睡]"},   {0x1F4A2, "[生气]"},
  // —— 物 / 庆祝 ——
  {0x1F389, "[庆祝]"}, {0x1F38A, "[庆祝]"}, {0x1F381, "[礼物]"}, {0x1F382, "[蛋糕]"},
  {0x1F339, "[玫瑰]"}, {0x1F337, "[花]"},   {0x1F338, "[花]"},   {0x1F33A, "[花]"},
  {0x2600,  "[太阳]"}, {0x1F319, "[月亮]"}, {0x2614,  "[雨]"},   {0x26A1,  "[闪电]"},
  {0x1F37A, "[啤酒]"}, {0x1F37B, "[干杯]"}, {0x2615,  "[咖啡]"}, {0x1F4B0, "[钱]"},
  {0x1F4F1, "[手机]"},
};
static const char* emojiName(uint32_t cp) {
  for (auto &e : EMOJI_NAMES) if (e.cp == cp) return e.name;
  return nullptr;
}
// emoji 的不可见组合码点(连接符 / 变体选择符 / 肤色修饰 / 键帽)— 直接吞掉, 不出占位
static bool isEmojiMod(uint32_t cp) {
  return cp == 0x200D                         ||  // ZWJ
         (cp >= 0xFE00 && cp <= 0xFE0F)       ||  // 变体选择符
         cp == 0x20E3                         ||  // 组合键帽
         (cp >= 0x1F3FB && cp <= 0x1F3FF)     ||  // 肤色修饰
         (cp >= 0xE0020 && cp <= 0xE007F);        // 标签
}

// emoji / 字体缺字处理: CN、JA 字体都显示不了的码点 → 转中文文字占位。
//   - 收录的常见 emoji 显具体名(查 EMOJI_NAMES, 如 👍→[赞] ❤️→[爱心])
//   - 未收录的兜底 [表情]; emoji 的组合码点(ZWJ/变体/肤色)整段吞掉
//   - 相邻且占位名相同的合并为一个(避免 👍👍👍 → [赞][赞][赞])
// ASCII(<0x80) 一律原样保留(空格/换行/标点不动)。
String cjkSanitize(const String &in) {
  auto &CN = lgfx::fonts::efontCN_16;
  auto &JA = lgfx::fonts::efontJA_16;
  lgfx::FontMetrics fm;
  String out, lastTok;
  const char *p = in.c_str();
  uint32_t cp;
  char buf[8];
  while ((cp = utf8Next(&p)) != 0) {
    bool ok = (cp < 0x80) ||
              (cp <= 0xFFFF && (CN.updateFontMetric(&fm, (uint16_t)cp) ||
                                JA.updateFontMetric(&fm, (uint16_t)cp)));
    if (ok) {                       // 字体能显示: 原样保留
      utf8Encode(cp, buf);
      out += buf;
      lastTok = "";
      continue;
    }
    if (isEmojiMod(cp)) continue;   // emoji 的组合码点: 吞掉
    const char *nm = emojiName(cp);
    String tok = nm ? String(nm) : String("[表情]");
    if (tok != lastTok) { out += tok; lastTok = tok; }   // 合并相邻相同占位
  }
  return out;
}

// 行距(>字高16 → 行间留白, 不再拥挤)。多行正文换行时每行下移此值。
#define CJK_LINE_H  21
// 字间距: 每个字符额外水平留白(像素), 避免字挨字挤
#define CJK_CHAR_SP  2

// 逐字布局绘制 UTF-8(中日 fallback), 支持垂直滚动裁剪。返回文本总逻辑行数。
//   x0:    左边界 / 换行回归点
//   yTop:  首行基准 y
//   lineH: 行距    chSp 字间距用 CJK_CHAR_SP
//   scrollLine: 跳过开头多少逻辑行(垂直滚动偏移)
//   yBot:  视口下界, 行底超出则不绘制(仅计数, 用于滚动)
int drawCJKScroll(const String &raw, int x0, int yTop, int lineH, int scrollLine, int yBot) {
  String s = cjkSanitize(raw);            // emoji 等不可显示码点先转 [表情] 占位
  auto &CN = lgfx::fonts::efontCN_16;
  auto &JA = lgfx::fonts::efontJA_16;
  lgfx::FontMetrics fm;
  const lgfx::IFont *cur = nullptr;
  canvas.setTextWrap(false);              // 自己管换行
  int line = 0, x = x0;
  const char *p = s.c_str();
  char buf[5];
  uint32_t cp;
  while ((cp = utf8Next(&p)) != 0) {
    const lgfx::IFont *f;
    if      (cp <= 0xFFFF && CN.updateFontMetric(&fm, (uint16_t)cp)) f = &CN;
    else if (cp <= 0xFFFF && JA.updateFontMetric(&fm, (uint16_t)cp)) f = &JA;
    else                                                            f = &CN;  // 兜底(已被 cjkSanitize 过滤, 一般不触发)
    utf8Encode(cp, buf);   // 码点重新编码为 UTF-8 短串
    if (f != cur) { canvas.setFont(f); cur = f; }
    int w = canvas.textWidth(buf);
    if (x > x0 && x + w > DISP_W) { line++; x = x0; }       // 越界换行(行首不强制换, 防死循环)
    int y = yTop + (line - scrollLine) * lineH;
    if (line >= scrollLine && y + 16 <= yBot) {             // 仅在可见区绘制(16=字高)
      canvas.setCursor(x, y);
      canvas.print(buf);
    }
    x += w + CJK_CHAR_SP;                                   // 字宽 + 字间距
  }
  return line + 1;                                          // 总逻辑行数
}

// 以 efontCN 为主、efontJA 兜底逐字绘制(中/日混排)。沿用当前光标, 不滚动, 画到屏底。
void printCJK(const String &s, int lineH) {
  drawCJKScroll(s, canvas.getCursorX(), canvas.getCursorY(), lineH, 0, DISP_H);
}
// 默认行距重载: 现有调用无需改
void printCJK(const String &s) { printCJK(s, CJK_LINE_H); }

// 单行绘制 UTF-8(中日 fallback + emoji 占位), 不换行; 整串宽度超过 maxW 时截断并以 "..." 结尾。
// 用于 App 名条 / 标题这类固定高度、不能换行的栏, 防止长文本折行压占正文区。
//   x0,y: 左上基准    maxW: 可用像素宽度
void drawCJKLine(const String &raw, int x0, int y, int maxW) {
  String s = cjkSanitize(raw);
  auto &CN = lgfx::fonts::efontCN_16;
  auto &JA = lgfx::fonts::efontJA_16;
  lgfx::FontMetrics fm;
  canvas.setTextWrap(false);
  char buf[8];
  const char *p;
  uint32_t cp;

  // 选字体并把码点编码到 buf(与下方绘制完全一致, 保证量宽准确)
  auto pick = [&](uint32_t c) -> const lgfx::IFont* {
    const lgfx::IFont *f;
    if      (c <= 0xFFFF && CN.updateFontMetric(&fm, (uint16_t)c)) f = &CN;
    else if (c <= 0xFFFF && JA.updateFontMetric(&fm, (uint16_t)c)) f = &JA;
    else                                                          f = &CN;
    utf8Encode(c, buf);
    return f;
  };

  // 第一遍: 量整串总宽, 判断是否需要截断
  int total = 0;
  p = s.c_str();
  while ((cp = utf8Next(&p)) != 0) {
    canvas.setFont(pick(cp));
    total += canvas.textWidth(buf) + CJK_CHAR_SP;
  }
  canvas.setFont(&CN);
  int ellW = canvas.textWidth("...");
  bool clip  = (total > maxW);
  int  limit = clip ? (maxW - ellW) : maxW;   // 截断时留出省略号宽度

  // 第二遍: 逐字绘制, 放不下就停
  int x = x0;
  const lgfx::IFont *cur = nullptr;
  p = s.c_str();
  while ((cp = utf8Next(&p)) != 0) {
    const lgfx::IFont *f = pick(cp);
    if (f != cur) { canvas.setFont(f); cur = f; }
    int w = canvas.textWidth(buf);
    if (clip && (x - x0) + w > limit) break;   // 再画就越界, 停下交给省略号
    canvas.setCursor(x, y);
    canvas.print(buf);
    x += w + CJK_CHAR_SP;
  }
  if (clip) {
    if (cur != &CN) canvas.setFont(&CN);
    canvas.setCursor(x, y);
    canvas.print("...");
  }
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
      int nx = canvas.getCursorX();                                 // 复选框前缀后的起点
      drawCJKLine(appFilters[a].name, nx, y + 2, DISP_W - nx - 2);  // app 名单行, 超长截断防折行串入下一行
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
  // 顶部 App 名条(单行, 超长截断)
  canvas.fillRect(0, 0, DISP_W, 18, (uint16_t)0x001F);
  canvas.setTextColor(TFT_WHITE, (uint16_t)0x001F);
  drawCJKLine(lastNotif.app, 4, 1, DISP_W - 6);
  // 标题(单行, 超长以 ... 截断, 不换行挤压正文)
  canvas.setTextColor(TFT_YELLOW, TFT_BLACK);
  drawCJKLine(lastNotif.title, 4, 24, DISP_W - 6);
  // 正文
  canvas.setTextColor(TFT_WHITE, TFT_BLACK);
  canvas.setCursor(4, 50);
  printCJK(lastNotif.msg);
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
  canvas.setTextColor(TFT_CYAN, TFT_BLACK);
  drawCJKLine(e.app, 4, 18, DISP_W - 6);       // App 名单行, 超长截断
  canvas.setTextColor(TFT_YELLOW, TFT_BLACK);
  drawCJKLine(e.title, 4, 40, DISP_W - 6);     // 标题单行, 超长 ... 截断, 不压正文
  // 正文: 可垂直滚动视口 (MSG_TOP..DISP_H)
  const int MSG_TOP = 66;
  canvas.setTextColor(TFT_WHITE, TFT_BLACK);
  int total = drawCJKScroll(e.msg, 4, MSG_TOP, CJK_LINE_H, notifScrollLine, DISP_H);
  int vis   = (DISP_H - MSG_TOP) / CJK_LINE_H;          // 视口可见行数
  notifBrowseMaxScroll = (total > vis) ? (total - vis) : 0;
  // 滚动提示箭头 (右边缘)
  canvas.setFont(&fonts::Font0);
  canvas.setTextColor(TFT_DARKGREY, TFT_BLACK);
  if (notifScrollLine > 0)                     { canvas.setCursor(DISP_W - 7, MSG_TOP);     canvas.print('^'); }
  if (notifScrollLine < notifBrowseMaxScroll)  { canvas.setCursor(DISP_W - 7, DISP_H - 8);  canvas.print('v'); }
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
  ancsNotifMs  = millis();   // 记最近一次弹通知时刻 (诊断"连着但不推": 看上条通知龄)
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
  notifScrollLine = 0;
}


