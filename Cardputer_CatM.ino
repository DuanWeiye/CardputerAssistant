// Cardputer_CatM.ino
// M5Stack Cardputer + SIM7080G Cat-M 模块 (povo Japan)
//
// Cat-M 模块连接方式 (Grove Port A):
//   Cardputer GPIO2 (SDA / 黄线) ← Cat-M 模块 TX  (CATM_RX_PIN)
//   Cardputer GPIO1 (SCL / 白线) → Cat-M 模块 RX  (CATM_TX_PIN)
//
// 按键说明 (主界面):
//   1 / 2    → 切换页面 (Claude Usage / DGX Status)
//   , / /    → 上一页 / 下一页
//   O        → 打开设置菜单
//   Enter    → 立即刷新当前页
//   D        → 切换调试日志 (仅 Claude 页)
//   ESC(`)   → 隐藏日志
//   G0       → 熄屏 / 亮屏
//   (设置菜单中)
//   ; / .    → 上/下移动光标
//   , / /    → 减小/增大数值
//   ESC(`)   → 保存并退出
//   Enter    → 进入端口透传 (仅对透传项有效)

#include <M5Cardputer.h>
#include <Preferences.h>
#include <WiFi.h>
#include <Update.h>
#include <NimBLEDevice.h>  // BLE 消息提醒 (ANCS) — NimBLE-Arduino 1.4.3
#include "pinyin_ime.h"   // 字符级拼音 IME 词典 (tools/gen_pinyin.py 生成)

#if CONFIG_FREERTOS_UNICORE
  #define ARDUINO_RUNNING_CORE 0
#else
  #define ARDUINO_RUNNING_CORE 1
#endif

// ── Cat-M 串口引脚 ─────────────────────────────────────────────────────────────
#define CATM_RX_PIN   1
#define CATM_TX_PIN   2
#define CATM_BAUD     115200

// ── 私密配置 (APN/服务器/密钥/persona UUID) ───────────────────────────────────
// 这些值在 secrets.h 里 (不入版本库)。首次使用: 复制 secrets.h.example 为 secrets.h 并填真实值。
#include "secrets.h"   // 提供 CATM_APN / SERVER_BASE / SERVER_SSL_HOST / AGENT_API_KEY / AGENT_PID

// ── 网络 & 服务器 ──────────────────────────────────────────────────────────────
#define PATH_CLAUDE       "/iot/claude"
#define PATH_DGX          "/iot/dgx"
#define PATH_HOME         "/iot/home"
#define NUM_PAGES         8
#define NOTIF_PAGE        7      // 通知页 (BLE 消息提醒) = Page 7

// ── Agent & Chat ──────────────────────────────────────────────────────────────
// 直连 agent: 弱终端 GET 入口(SIM7080G HTTPS POST 不可用), 提交带记忆的对话; 轮询复用 result 接口
#define PATH_AGENT_CHAT_SUBMIT "/agent/api/device/chat/" AGENT_PID "/submit"
#define PATH_AGENT_RESULT      "/agent/api/result/" AGENT_PID "/"
#define CHAT_BODYLEN      4096

// ── OTA ───────────────────────────────────────────────────────────────────────
#define FIRMWARE_VERSION  "0.1"
#define PATH_OTA_VER      "/iot/ota/version.txt"
#define PATH_OTA_BIN      "/iot/ota/cardputer.bin"
#define OTA_CHUNK_SIZE    4096

// ── 节电 CPU 频率 ──────────────────────────────────────────────────────────────
#define CPU_FREQ_LOW     10
#define CPU_FREQ_HIGH    80  // I2S/PDM 需要 PLL 激活, 10MHz 时 PLL 关闭会触发 IWDT
// 注: 试过连上后降 40MHz 省电, 实测会把 BLE 链路搞成"幽灵连接"(设备以为连着但
//     射频半死, iPhone 连不上、通知不推) → 40MHz 对 ANCS 不可行, BLE 期间必须 80MHz。

// ── DTU 轮询间隔 ───────────────────────────────────────────────────────────────
#define CHECK_DTU_INTERVAL_GOOD_MS   30000
#define CHECK_DTU_INTERVAL_POOR_MS   15000
#define CHECK_DTU_INTERVAL_SLEEP_MS  300000  // 灭屏驻车: 状态轮询拉到 5min(没人看状态页, 别每30s折腾模块); 亮屏立即刷新

// ── 蜂窝按需驻车(省电) ──────────────────────────────────────────────────────────
// 通知走 BLE, 蜂窝只在数据页/Chat/OTA 时才用 → 不用时 CFUN=0 关射频, 用到再唤醒。
// 改 DTU_AUTO_PARK 为 0 即彻底禁用(模块常驻在网, 回到旧行为)。见 net_dtu.ino cellularNeeded。
#define DTU_AUTO_PARK        1
#define DTU_PARK_IDLE_MS     30000   // 不需要蜂窝持续 30s → 驻车(CFUN=0)

// ── 设置默认值 ─────────────────────────────────────────────────────────────────
#define DEFAULT_FETCH_INTERVAL_MIN    5
#define DEFAULT_SCREEN_OFF_SEC        30
#define DEFAULT_BRIGHTNESS            120
#define FETCH_INTERVAL_MIN_MIN        1
#define FETCH_INTERVAL_MAX_MIN        60
#define SCREEN_OFF_MIN_SEC            5
#define SCREEN_OFF_MAX_SEC            600
#define BRIGHTNESS_MIN                10
#define BRIGHTNESS_MAX                255
#define DEFAULT_NOTIF_SEC            10     // 来消息亮屏秒数
#define NOTIF_SEC_MIN                5
#define NOTIF_SEC_MAX                60
#define SETTINGS_COUNT               6      // 设置页项数 (超一屏, 可滚动)

// ── NVS 键名 ───────────────────────────────────────────────────────────────────
#define PREFS_NS          "catm"
#define PREF_FETCH_INT    "fetch_int"
#define PREF_SCREEN_OFF   "screen_off"
#define PREF_BRIGHTNESS   "brightness"
#define PREF_BLE_EN       "ble_en"      // 蓝牙通知总开关
#define PREF_NOTIF_SEC    "notif_sec"   // 来消息亮屏秒数
#define PREF_APP_FILTERS  "app_filters" // App 过滤列表 (序列化存储)

// ── 屏幕尺寸 (横屏 rotation=1) ────────────────────────────────────────────────
#define DISP_W  240
#define DISP_H  135

// ── 离屏画布 ──────────────────────────────────────────────────────────────────
M5Canvas canvas(&M5Cardputer.Display);

// ── DTU 状态 ──────────────────────────────────────────────────────────────────
volatile bool isDTUReady    = false;
volatile bool isDTUBusy     = true;
volatile bool isDTUNeedSend = false;
volatile bool dtuSleeping   = false;
volatile bool dtuParked     = false;  // 蜂窝驻车中(CFUN=0 关射频省电), 顶栏显示 z; 见 net_dtu.ino
volatile bool passthroughMode = false;

int      sigLevel     = 0;
String   lastResponse = "";
String   consoleLog   = "";
String   statusLine   = "Starting...";

// ── 电池状态 ───────────────────────────────────────────────────────────────────
float    batV         = 0.0f;
int      batPct       = 0;
uint32_t lastBatTime  = 0;
#define  BAT_UPDATE_MS  25000

// ── 电量曲线日志 (RTC 内存环形缓冲, 移植自 ~/Documents/md/POWERLOG_SPEC.md) ──────────────
// Cardputer/StampS3 无电流传感器 (getBatteryCurrent 在 S3 上返回 0), 故只记录
// 电压 + 电量 %, 用 Δ%/容量 反推平均功耗。条目 8 字节, RTC slow mem ≈ 8KB。
struct __attribute__((packed)) PwrLogEntry {
  uint32_t ts;     // epoch 秒 (0 = RTC 时钟尚未同步)
  uint16_t mv;     // 电池电压, 毫伏
  uint8_t  pct;    // 电量百分比
  uint8_t  flags;  // 预留 (原充电位已弃用: Cardputer 充电检测不可信)
};

#define PWRLOG_MAGIC  0x50574C33UL          // 'PWL3' — 布局变化时 +1
#define PWRLOG_MS     120000UL              // 采样周期 (2 分钟)
#define PWRLOG_CAP    360                   // 环大小 → 360*2min = 12h 窗口
                                            // 360 * 8B = 2.88KB RTC slow mem
#define BATTERY_MAH   1520                   // Cardputer 内置电池容量 (用于功耗反推)
#define PWRLOG_VMAX_MV  4200                 // 曲线 Y 轴上限: 满电 (固定量程, 非动态)
#define PWRLOG_VMIN_MV  3000                 // 曲线 Y 轴下限: 没电 (对应 voltToPercent 的 0%)

RTC_NOINIT_ATTR static uint32_t    pwrlogMagic;
RTC_NOINIT_ATTR static uint16_t    pwrlogHead;    // 下一个写入槽 (0..CAP-1)
RTC_NOINIT_ATTR static uint16_t    pwrlogCount;   // 有效条目数 (0..CAP)
RTC_NOINIT_ATTR static PwrLogEntry pwrlogBuf[PWRLOG_CAP];

uint32_t lastPwrLogMs = 0;
bool     pwrlogClearArmed = false;   // Power 页 'c' 清空二次确认: 首按置位, 再按执行

// ── 显示 & 设置状态 ────────────────────────────────────────────────────────────
int      fetchIntervalMin  = DEFAULT_FETCH_INTERVAL_MIN;
int      screenOffSec      = DEFAULT_SCREEN_OFF_SEC;
int      displayBrightness = DEFAULT_BRIGHTNESS;
bool     screenOn          = true;
bool     inSettings        = false;
int      settingsSel       = 0;
int      settingsScroll    = 0;
int      currentPage       = 0;  // 0=Claude Usage  1=DGX Status

uint32_t lastKeyTime    = 0;
uint32_t lastFetchTime  = 0;
uint32_t lastScreenTime = 0;

Preferences prefs;

// ── BLE 消息提醒 (ANCS) 状态 ──────────────────────────────────────────────────
bool     bleEnabled    = false;             // 总开关 (Preferences 持久化)
int      notifWakeSec  = DEFAULT_NOTIF_SEC;  // 来消息亮屏秒数
// App 通知过滤: 动态记住每个来过通知的 app, 默认开, 用户只需关掉不想要的
#define APP_FILTER_MAX 24
struct AppFilter {
  String id;        // bundle id, 如 com.tencent.xin
  String name;      // 显示名 (取不到则同 id)
  bool   enabled;   // 是否提醒
};
AppFilter appFilters[APP_FILTER_MAX];
int       appFilterCount = 0;

// 连接态: OFF=功能关 / IDLE=开但未配对 / BONDED_DISC=已配对未连 / CONNECTED=已连接
enum BleConnState { BLE_OFF, BLE_IDLE, BLE_BONDED_DISC, BLE_CONNECTED };
BleConnState bleState = BLE_OFF;
volatile char ancsDbg[48] = "BLE 就绪";   // BLE/ANCS 调试状态行 (回调写, 通知页底部显示)
volatile bool   notifPending = false;      // ANCS 收到通知 → 主任务亮屏弹窗(回调在BLE host task不能碰LCD)
volatile bool   bleUiDirty   = false;      // BLE 连接/配对状态变化 → 主任务重画(回调在BLE host task不能碰LCD)

struct NotifItem {
  String  app   = "";    // App 显示名
  String  title = "";
  String  msg   = "";
  bool    seen  = false; // 已在消息浏览里看过 → 退出浏览时清除
};

#define NOTIF_QUEUE_MAX 20
NotifItem notifQueue[NOTIF_QUEUE_MAX];       // 留存消息队列 (满则丢最旧, [0]=最旧)
int      notifQCount   = 0;

NotifItem lastNotif;                          // 来消息时弹窗显示的那条
bool     notifShowing  = false;               // 正在全屏弹窗
uint32_t notifHideAt   = 0;                   // 弹窗到点自动息屏时刻 (millis)

bool     notifBrowse    = false;              // 主屏 m 进入的消息浏览模式
int      notifBrowseIdx = 0;                  // 浏览当前索引
int      notifScrollLine = 0;                 // 浏览页长消息垂直滚动行偏移
int      notifBrowseMaxScroll = 0;            // 当前消息可滚动的最大行偏移 (drawNotifBrowse 算, 按键用)
int      notifSel       = 0;                  // 通知页光标 (0=总开关 1=亮屏秒 2..=类别)
int      notifScroll    = 0;                  // 通知页滚动起点

// 未读数 = 队列里未 seen 的条数 (顶栏信封显示)
static int notifUnread() {
  int n = 0;
  for (int i = 0; i < notifQCount; i++) if (!notifQueue[i].seen) n++;
  return n;
}

// BLE 开启时 CPU 须常驻 80MHz (蓝牙协议栈需要; 降 40MHz 会致幽灵连接, 见上方注释); 否则 10MHz 省电。dB 表录音另行临时升频。
static inline int cpuBase() { return bleEnabled ? CPU_FREQ_HIGH : CPU_FREQ_LOW; }

// ── Claude 数据结构 ───────────────────────────────────────────────────────────
struct ClaudeInfo {
  float  fiveHrPct     = 0;
  String fiveHrReset   = "";
  float  sevenDayPct   = 0;
  String sevenDayReset = "";
  float  extraUsed     = 0;
  float  extraRemain   = 0;
  bool   extraEnabled  = false;
  String updatedAt     = "";
  bool   valid         = false;
};
ClaudeInfo claudeData;
bool     showLog      = false;
String   carrierName  = "";
bool     ntpSynced    = false;
uint32_t ntpBaseSecs  = 0;
uint32_t ntpMillisAt  = 0;
uint32_t claudeUpdatedMillis = 0;
bool     claudeFetchFailed   = false;

// ── DGX 数据结构 ──────────────────────────────────────────────────────────────
struct DgxInfo {
  int  memPct  = 0;
  int  memGb   = 0;
  int  tempC   = 0;
  int  powerW  = 0;
  bool valid   = false;
};
DgxInfo  dgxData;
uint32_t dgxUpdatedMillis = 0;
bool     dgxFetchFailed   = false;

// ── Home 数据结构 ─────────────────────────────────────────────────────────────
struct HomeInfo {
  float temp  = 0.0f;
  float hum   = 0.0f;
  bool  valid = false;
};
HomeInfo homeData;
uint32_t homeUpdatedMillis = 0;
bool     homeFetchFailed   = false;

// ── OTA 状态 ──────────────────────────────────────────────────────────────────
volatile bool     otaNeedStart        = false;
volatile bool     otaRunning          = false;
volatile bool     otaAwaitingConfirm  = false;
volatile int8_t   otaConfirmResult    = -1;   // -1=pending 0=cancel 1=confirm
volatile uint32_t otaTransferred      = 0;
volatile uint32_t otaTotal            = 0;
String            otaStatus           = "";
String            otaNewVer           = "";
static uint8_t    otaBuf[OTA_CHUNK_SIZE];

// ── dB 监听 ───────────────────────────────────────────────────────────────────
bool     dbListening    = false;
float    dbCurrent      = 0.0f;
float    dbMax          = 0.0f;
int      micWarmup      = 0;   // 跳过 begin() 后 DMA 缓冲区里的残留垃圾帧
int16_t  micBuf[256];

// ── Chat 状态 (Page 5) ─────────────────────────────────────────────────────
#define CHAT_IDLE      0
#define CHAT_SUBMIT    1   // DTU: POST task 到 agent
#define CHAT_POLLING   2   // DTU: 轮询 result
#define CHAT_DONE      3
#define CHAT_ERROR     4

static String   chatInput        = "";
static String   chatDisplay      = "";
static String   chatRunId        = "";
static uint8_t  chatState        = CHAT_IDLE;
static uint32_t chatPollNext     = 0;
static uint32_t chatThinkStart   = 0;
static bool     chatInputMode    = false;     // true=键盘输入模式, false=浏览模式

// ── 拼音 IME 状态 (chat 页, opt 键切换中/英) ──
#define IME_PAGE 8                            // 候选每页个数 (数字键 1-8 选字)
static bool     chatCN           = false;     // true=拼音输入, false=英文直输
static String   pyBuf            = "";        // 当前拼音组合缓冲
static int      pyPage           = 0;         // 候选翻页


// ── 前置声明 ───────────────────────────────────────────────────────────────────
void   TaskDTU(void *pvParameters);
bool   ResetDTU();
bool   CheckDTUStatus();
bool   catmAddrIsIPv4(const String &cnactResp);
bool   catmForceIPv4();
String doShGet(String path, int &outCode);
void   fetchAllData();
void   parseClaudeData(String body);
void   parseDgxData(String body);
void   parseHomeData(String body);
String SendATCommand(String cmd, unsigned long timeout);
void   logLine(String msg);
void   wakeupDTU();
void   updateBattery();
int    voltToPercent(float v);
void   pwrlogInit();
void   pwrlogAppend();
void   checkSerialCommands();
void   pwrlogClear();
void   drawPowerContent();
void   drawTopRow();
void   drawBleIcon(int x, int y, uint16_t bg);
void   drawMain();
void   drawClaudeContent();
void   drawDgxContent();
void   drawHomeContent();
void   drawTimeContent();
void   drawDbContent();
void   drawStdHeader(const char *title);
void   drawOtaProgress();
void   stopListening();
void   performOTA();
bool   readOtaChunk(uint8_t *buf, int len, unsigned long timeoutMs);
void   drawSettings();
void   bleStart();
void   bleStop();
void   blePoll();
void   notifInject(const String &appId, const String &appName, const String &title, const String &msg);
int    appFilterFind(const String &id);
int    appFilterEnsure(const String &id, const String &name);
void   appFilterRemove(int idx);
void   saveAppFilters();
void   loadAppFilters();
void   drawNotifContent();
void   drawNotifPopup();
void   drawNotifBrowse();
void   notifBrowseExit();
void   runPassthrough();
void   handleSettingsKey(Keyboard_Class::KeysState &ks);
void   switchPage(int newPage);
void   screenWake();
void   screenSleep();
String uptimeStr();
String uptimeHMS();
String doShPost(String path, const uint8_t *body, int bodyLen, int &outCode, int method = 3);
String jsonUnescape(const String &s);
bool   chatConnect();
void   chatSubmit();
void   chatPoll();
void   drawChatContent();

// =============================================================================
void setup() {
  auto cfg = M5.config();
  M5Cardputer.begin(cfg, true);
  WiFi.mode(WIFI_OFF);
  // 蓝牙: 不用则关掉省电(下方据 bleEnabled 决定); 用则交给 bleStart()

  M5Cardputer.Display.setRotation(1);
  M5Cardputer.Display.setBrightness(120);
  M5Cardputer.Display.fillScreen(BLACK);

  canvas.setColorDepth(16);
  canvas.createSprite(DISP_W, DISP_H);

  Serial.begin(115200);

  prefs.begin(PREFS_NS, false);
  fetchIntervalMin = constrain(
    prefs.getInt(PREF_FETCH_INT, DEFAULT_FETCH_INTERVAL_MIN),
    FETCH_INTERVAL_MIN_MIN, FETCH_INTERVAL_MAX_MIN);
  screenOffSec = constrain(
    prefs.getInt(PREF_SCREEN_OFF, DEFAULT_SCREEN_OFF_SEC),
    SCREEN_OFF_MIN_SEC, SCREEN_OFF_MAX_SEC);
  displayBrightness = constrain(
    prefs.getInt(PREF_BRIGHTNESS, DEFAULT_BRIGHTNESS),
    BRIGHTNESS_MIN, BRIGHTNESS_MAX);
  M5Cardputer.Display.setBrightness(displayBrightness);

  bleEnabled   = prefs.getBool(PREF_BLE_EN, false);
  notifWakeSec = constrain(prefs.getInt(PREF_NOTIF_SEC, DEFAULT_NOTIF_SEC),
                           NOTIF_SEC_MIN, NOTIF_SEC_MAX);
  loadAppFilters();

  lastKeyTime   = millis();
  lastFetchTime = millis();  // 定时器从现在算, 首次由 isDTUNeedSend 驱动

  updateBattery();

  pwrlogInit();      // 校验/重建 RTC 环 (跨软复位保留, 冷启动重置)
  pwrlogAppend();    // 启动即记一笔 (复位后第一点)
  lastPwrLogMs = millis();

  xTaskCreatePinnedToCore(TaskDTU, "TaskDTU",
                          8192, NULL, 2, NULL,
                          ARDUINO_RUNNING_CORE);

  isDTUNeedSend = true;  // 启动后立即全量刷新

  setCpuFrequencyMhz(cpuBase());   // BLE 需 80MHz, 必须在 bleStart 前切好
  if (bleEnabled) bleStart();      // 恢复上次 BLE 开关状态
  else            btStop();        // 不用蓝牙: 关控制器省电
  drawMain();
  Serial.println("setup(): Done.");
}

// =============================================================================
void loop() {
  M5Cardputer.update();

  // ── G0 (BtnA): 亮屏时熄屏, 熄屏时亮屏 ──
  if (M5Cardputer.BtnA.wasPressed()) {
    if (!screenOn)          { screenWake(); lastKeyTime = millis(); }
    else if (!otaRunning)   { screenSleep(); }
  }

  // ── 键盘处理 ──
  if (M5Cardputer.Keyboard.isChange() && M5Cardputer.Keyboard.isPressed()) {
    Keyboard_Class::KeysState ks = M5Cardputer.Keyboard.keysState();
    lastKeyTime = millis();

    if (otaAwaitingConfirm) {
      if (!screenOn) screenWake();
      for (char c : ks.word) {
        otaConfirmResult = (c == 'y' || c == 'Y') ? 1 : 0;
        break;
      }
    } else if (notifShowing) {
      // 弹窗显示中: 任意键关弹窗, 回正常屏幕 (之后按 screenOffSec 正常息屏)
      notifShowing = false;
      drawMain();
    } else if (notifBrowse) {
      // 消息浏览: ←,/→/ 切换消息, ↑;/↓. 滚动长消息(↓到底再按进下一条), ` 或 m 退出
      bool quit = false;
      for (char c : ks.word) {
        if (c == '`' || c == 'm' || c == 'M') { quit = true; break; }
        else if (c == ',') {                                   // ← 上一条
          if (notifBrowseIdx > 0) { notifBrowseIdx--; notifScrollLine = 0; }
        } else if (c == '/') {                                 // → 下一条
          if (notifBrowseIdx < notifQCount - 1) { notifBrowseIdx++; notifScrollLine = 0; }
        } else if (c == ';') {                                 // ↑ 上滚
          if (notifScrollLine > 0) notifScrollLine--;
        } else if (c == '.') {                                 // ↓ 下滚, 到底则进下一条
          if (notifScrollLine < notifBrowseMaxScroll) notifScrollLine++;
          else if (notifBrowseIdx < notifQCount - 1) { notifBrowseIdx++; notifScrollLine = 0; }
        }
      }
      if (quit) { notifBrowseExit(); drawMain(); }
      else {
        if (notifQCount > 0) notifQueue[notifBrowseIdx].seen = true;  // 看到即已读
        drawMain();
      }
    } else if (!screenOn) {
      screenWake();
    } else if (inSettings) {
      handleSettingsKey(ks);
    } else if (currentPage == 5 && chatInputMode && chatState != CHAT_ERROR) {
      // ── Chat 页 输入模式 (opt 切换中/英, CN 下走拼音 IME) ──
      bool editable = (chatState == CHAT_IDLE || chatState == CHAT_DONE);

      if (ks.opt && ks.word.empty() && !ks.enter && !ks.del) {
        chatCN = !chatCN;                  // opt: 切换中英文
        pyBuf = ""; pyPage = 0;
        drawMain();
      } else {
        uint16_t cOff = 0; uint8_t cCnt = 0;
        bool hasCand = chatCN && pyBuf.length() && imeLookup(pyBuf, cOff, cCnt);

        for (char c : ks.word) {
          if (c == '`') {                  // Esc: 退出输入并重置
            chatInput = ""; chatDisplay = ""; chatRunId = "";
            chatState = CHAT_IDLE; chatInputMode = false;
            chatCN = false; pyBuf = ""; pyPage = 0;
            break;
          }
          if (!editable) continue;
          if (chatCN) {
            if (c >= 'a' && c <= 'z') {                 // 拼音字母
              pyBuf += c; pyPage = 0;
              hasCand = imeLookup(pyBuf, cOff, cCnt);
            } else if (c == ' ') {                      // 空格: 选第一个候选 / 否则插空格
              if (hasCand) { appendUtf8(chatInput, PY_CHARS[cOff + pyPage * IME_PAGE]);
                             pyBuf = ""; pyPage = 0; hasCand = false; }
              else chatInput += ' ';
            } else if (c >= '1' && c <= '9') {          // 数字: 选当前页第 n 个 / 否则插数字
              if (hasCand) {
                int idx = pyPage * IME_PAGE + (c - '1');
                if (c - '1' < IME_PAGE && idx < cCnt) {
                  appendUtf8(chatInput, PY_CHARS[cOff + idx]);
                  pyBuf = ""; pyPage = 0; hasCand = false;
                }
              } else chatInput += c;
            } else if (c == '-' || c == '_') {          // 上一页候选 (键贴纸 -)
              if (hasCand && pyPage > 0) pyPage--;
            } else if (c == '=' || c == '+') {          // 下一页候选 (键贴纸 +)
              if (hasCand && (pyPage + 1) * IME_PAGE < cCnt) pyPage++;
            } else if (!pyBuf.length()) {               // 其它符号: 无待定拼音时直插
              chatInput += c;
            }
          } else {
            chatInput += c;                             // 英文模式: 直接追加
          }
        }

        if (ks.del) {
          if (chatCN && pyBuf.length()) { pyBuf.remove(pyBuf.length() - 1); pyPage = 0; }
          else if (!chatInput.isEmpty())  chatInput.remove(chatInput.length() - 1);
        }

        if (ks.enter) {
          if (chatCN && pyBuf.length()) {               // 有待定拼音: 先上屏首候选, 不提交
            uint16_t o; uint8_t n;
            if (imeLookup(pyBuf, o, n)) appendUtf8(chatInput, PY_CHARS[o + pyPage * IME_PAGE]);
            pyBuf = ""; pyPage = 0;
          } else {
            bool canSubmit = editable && !chatInput.isEmpty() && !isDTUBusy;
            if (canSubmit) { chatDisplay = "思考中..."; chatRunId = ""; chatState = CHAT_SUBMIT; }
          }
        }
        drawMain();
      }
    } else {
      // 通知页 del 键: 删除当前选中的 App 类型 (项0=总开关不删)
      if (ks.del && currentPage == NOTIF_PAGE && notifSel >= 1 && notifSel - 1 < appFilterCount) {
        appFilterRemove(notifSel - 1);
        if (notifSel > appFilterCount) notifSel = appFilterCount;   // 删末项后光标回退
        drawMain();
      }
      for (char c : ks.word) {
        if (c == 'o' || c == 'O') {
          inSettings  = true;
          settingsSel = 0;
          drawSettings();
          break;
        }
        // Power 页清空待确认: 按下任何非 'c' 键即取消
        if (currentPage == 6 && c != 'c' && c != 'C') pwrlogClearArmed = false;
        if (c == '1') { switchPage(0); break; }
        if (c == '2') { switchPage(1); break; }
        if (c == '3') { switchPage(2); break; }
        if (c == '4') { switchPage(3); break; }
        if (c == '5') { switchPage(4); break; }
        if (c == '6') { switchPage(5); break; }
        if (c == '7') { switchPage(6); break; }
        if ((c == 'c' || c == 'C') && currentPage == 6) {
          if (!pwrlogClearArmed) {
            pwrlogClearArmed = true;          // 首按: 进入待确认, 提示再按一次
          } else {
            pwrlogClearArmed = false;         // 再按: 真正清空
            pwrlogClear(); pwrlogAppend(); lastPwrLogMs = millis();
          }
          drawMain(); break;
        }
        // 通知页光标 (;. 上下移动, 不与翻页冲突)
        if (currentPage == NOTIF_PAGE && c == ';') { if (notifSel > 0) notifSel--; drawMain(); break; }
        if (currentPage == NOTIF_PAGE && c == '.') { if (notifSel < appFilterCount) notifSel++; drawMain(); break; }
        if (currentPage == NOTIF_PAGE && (c == 'b' || c == 'B')) {   // 清除本机配对(调试)
          if (bleEnabled) { NimBLEDevice::deleteAllBonds(); strcpy((char *)ancsDbg, "已清除本机配对"); }
          drawMain(); break;
        }
        if (c == '8') { switchPage(NOTIF_PAGE); break; }
        if (c == 'm' || c == 'M') {                 // 进消息浏览 (有留存才进)
          if (notifQCount > 0) { notifBrowse = true; notifBrowseIdx = 0; notifScrollLine = 0; notifQueue[0].seen = true; drawMain(); }
          break;
        }
        if (c == ',') { switchPage((currentPage - 1 + NUM_PAGES) % NUM_PAGES); break; }
        if (c == '/') { switchPage((currentPage + 1) % NUM_PAGES); break; }
        if (c == 'd' || c == 'D') {
          showLog = !showLog; drawMain();
          break;
        }
        if (c == '`') {
          if (showLog) { showLog = false; drawMain(); }
          else if (currentPage == 5) {
            chatInput = ""; chatDisplay = ""; chatRunId = "";
            chatState = CHAT_IDLE; chatInputMode = false;
            drawMain();
          }
          break;
        }
      }
      if (ks.enter) {
        if (currentPage == 4) {
          if (!dbListening) {
            dbCurrent   = 0.0f;
            dbMax       = 0.0f;
            setCpuFrequencyMhz(CPU_FREQ_HIGH);
            M5Cardputer.Mic.begin();
            micWarmup   = 20;  // 丢弃前20帧 DMA 残留垃圾 (~320ms)
            dbListening = true;
          } else {
            stopListening();
          }
          drawMain();
        } else if (currentPage >= 1 && currentPage <= 3) {
          isDTUNeedSend = true;
          lastFetchTime = millis();
        } else if (currentPage == 5) {
          if (chatState == CHAT_ERROR || chatState == CHAT_DONE) {
            chatDisplay = ""; chatRunId = ""; chatState = CHAT_IDLE;
          }
          chatInputMode = true;
          drawMain();
        } else if (currentPage == NOTIF_PAGE) {
          if (notifSel == 0) {                 // 总开关 (亦切 CPU 频率/启停 BLE)
            bleEnabled = !bleEnabled;
            prefs.putBool(PREF_BLE_EN, bleEnabled);
            if (bleEnabled) {
              setCpuFrequencyMhz(CPU_FREQ_HIGH);   // 先升频再 init (否则 IWDT 死机)
              bleStart();
            } else {
              bleStop();
              setCpuFrequencyMhz(CPU_FREQ_LOW);     // 先停 BLE 再降频
            }
          } else {                             // App 开关 toggle
            int a = notifSel - 1;
            if (a >= 0 && a < appFilterCount) {
              appFilters[a].enabled = !appFilters[a].enabled;
              saveAppFilters();
            }
          }
          drawMain();
        }
      }
    }
  }

  // ── 自动熄屏 (弹窗显示中由 notifHideAt 管超时, 普通息屏不介入, 否则黑屏来消息会被立刻掐灭) ──
  if (screenOn && !otaRunning && !notifShowing && millis() - lastKeyTime > (uint32_t)screenOffSec * 1000) {
    screenSleep();
  }

  // ── 定时触发请求 (仅数据页 1-3) ──
  if (!inSettings && currentPage >= 1 && currentPage <= 3 &&
      millis() - lastFetchTime >= (uint32_t)fetchIntervalMin * 60000UL) {
    isDTUNeedSend = true;
    lastFetchTime = millis();
  }

  // ── 电池更新 ──
  if (millis() - lastBatTime >= BAT_UPDATE_MS) {
    updateBattery();
  }

  // ── 电量曲线采样 (无论屏幕开关都跑, 只是几个寄存器读) ──
  if (millis() - lastPwrLogMs >= PWRLOG_MS) {
    lastPwrLogMs = millis();
    pwrlogAppend();
  }

  // ── 串口命令: log / logclear / help (powerlog 存档导出, SPEC §5/§6) ──
  checkSerialCommands();

  // ── 画面刷新 (dB/Chat 录音中 200ms, 其他 1s) ──
  {
    bool fastRefresh = (currentPage == 4 && dbListening && screenOn);
    uint32_t interval = fastRefresh ? 200 : 1000;
    if (screenOn && millis() - lastScreenTime >= interval) {
      lastScreenTime = millis();
      if (otaRunning) lastKeyTime = millis();  // OTA 中持续刷新防息屏计时器
      if (!inSettings) drawMain();
    }
  }

  // ── dB 非阻塞采样 (页面4监听中) ──
  if (currentPage == 4 && dbListening) {
    if (M5Cardputer.Mic.record(micBuf, 256, 16000, false)) {
      if (micWarmup > 0) {
        micWarmup--;   // 丢弃 DMA 启动初期的垃圾帧, 不计入 dbMax
      } else {
        int64_t sum = 0;
        for (int i = 0; i < 256; i++) sum += (int64_t)micBuf[i] * micBuf[i];
        float rms = sqrtf((float)sum / 256.0f);
        float db  = constrain(20.0f * log10f(rms + 1.0f), 0.0f, 90.0f);
        dbCurrent = db;
        if (db > dbMax) dbMax = db;
      }
    }
  }

  // ── ANCS 收到通知: 主任务里亮屏弹窗 (回调在 BLE host task 不能碰 LCD) ──
  if (notifPending) {
    notifPending = false;
    notifShowing = true;
    notifBrowse  = false;
    notifHideAt  = millis() + (uint32_t)notifWakeSec * 1000;
    if (!screenOn) screenWake(); else lastKeyTime = millis();
    drawMain();
  }

  // ── BLE 连接/配对状态变化: 主任务重画顶栏图标 (回调只置标志, 不碰 LCD) ──
  if (bleUiDirty) {
    bleUiDirty = false;
    if (screenOn && !notifShowing && !notifBrowse) drawMain();
  }

  // ── 通知弹窗到点自动息屏 ──
  if (notifShowing && (int32_t)(millis() - notifHideAt) >= 0) {
    notifShowing = false;
    screenSleep();
  }

  // ── BLE 事件轮询 (阶段2: ANCS) ──
  if (bleEnabled) blePoll();

  delay(50);
}




















// =============================================================================
// 屏幕布局
//
//  [ 0-13  ] 顶栏: 信号格 / 时间 / 电池
//  [ 14-27 ] 状态行: 运营商 / 页面标题 / UP次数
//  [   28  ] 分隔线
//  [ 29-134] 内容区 (Claude Usage / DGX Status / 日志)
// =============================================================================














// =============================================================================
void stopListening() {
  if (dbListening) {
    M5Cardputer.Mic.end();
    dbListening = false;
    setCpuFrequencyMhz(cpuBase());  // I2S 关闭后可降回省电频率
  }
}





















