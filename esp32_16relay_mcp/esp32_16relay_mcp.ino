#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <LittleFS.h>
#include <WebSocketMCP.h>
#include <ArduinoJson.h>
#include <esp_system.h>
#include <esp_mac.h>

/*
  板子类型：esp32
  作者：高高
  淘宝店铺：https://mtools.taobao.com
  旺旺：亲亲雨甄
  开发板：ESP32 Dev Module
  烧写模式：QIO
  编程环境：推荐 ESP32 Arduino 核心 3.x
  分区表：需选择含 SPIFFS/LittleFS 的分区（如 "Default 4MB with spiffs"）
  版本：V16.1.5  LittleFS存储 + WiFi重试兜底 + 同步扫描 + SandColor UI，重试次数默认 0，适配 ESP32 Arduino 核心 3.x，控制页减负 + 复位来源诊断 + 热点防闪断，控制页去掉页脚
*/
#define FIRMWARE_VERSION "V16.1.5"

#define ch1  25
#define ch2  33
#define ch3  27
#define ch4  26
#define ch5  12
#define ch6  32
#define ch7  17
#define ch8  13
#define ch9  4
#define ch10 16
#define ch11 18
#define ch12 19
#define ch13 23
#define ch14 2
#define ch15 21
#define ch16 22
#define LED     15
#define KEY_CLR 0
#define CH_ON  HIGH
#define CH_OFF LOW
#define LED_ON HIGH
#define LED_OFF LOW

#define MAX_SCAN 20

WebServer webServer(80);
DNSServer dnsServer;
WebSocketMCP mcpClient;

bool chState[16] = {false};
const uint8_t chPin[16] = {
    ch1,ch2,ch3,ch4,
    ch5,ch6,ch7,ch8,
    ch9,ch10,ch11,ch12,
    ch13,ch14,ch15,ch16
};
String chName[16];
const String defaultChName[16] = {
    "第一路","第二路","第三路","第四路",
    "第五路","第六路","第七路","第八路",
    "第九路","第十路","第十一路","第十二路",
    "第十三路","第十四路","第十五路","第十六路"
};

bool mcpOnline = false;
bool isAPMode = false;
unsigned long ledTimer = 0;
const unsigned long blinkInterval = 800;

unsigned long keyPressStart = 0;
const unsigned long keyHoldTime = 2000;
const unsigned long factoryHoldTime = 10000;   // 长按 10 秒恢复出厂设置
bool clearingFlag = false;
bool factoryFlag = false;
/* 软件重启来源标记：RTC 内存在软件复位后保留，用于区分“保存配置重启”和“恢复出厂重启” */
RTC_NOINIT_ATTR uint32_t bootSrcFlag;
#define BOOTSRC_MAGIC   0x5A5A0000u
#define BOOTSRC_FACTORY 1u
#define BOOTSRC_SAVE    2u
const char* bootSrcText = "";

bool triggerAP = false;
unsigned long apDelayTimer = 0;
const unsigned long apDelayMs = 1500;
bool triggerSTA = false;
unsigned long staDelayTimer = 0;

// 配置（存于 LittleFS /config.json）
String cfg_wifi_ssid = "";
String cfg_wifi_pwd  = "";
String cfg_mcp_token = "";
String boardSuffix = "01";
uint8_t cfg_wifi_retry = 0;   // 0=只连WiFi不兜底; >0=尝试N次后进AP兜底
String apSSID = "";

// 运行期 WiFi 重连状态机
bool wifiConnecting = false;
uint8_t wifiFailCount = 0;
unsigned long wifiReconnTimer = 0;
unsigned long wifiConnectStart = 0;
const unsigned long wifiConnectTimeout = 8000;
const unsigned long wifiReconnInterval = 5000;

// MCP 重连保护
unsigned long mcpLastBegin = 0;
const unsigned long mcpRebeginInterval = 30000;
unsigned long lastMcpRegister = 0;
bool mcpToolsRegistered = false;

// 异步扫描缓存
bool scanRunning = false;
bool scanReady = false;
uint8_t scanCount = 0;
String scanSsids[MAX_SCAN];
int32_t scanRssis[MAX_SCAN];
uint8_t scanEncs[MAX_SCAN];

/* ========================= 基础工具 ========================= */

/**
 * 功能：读取 STA WiFi MAC 地址，生成热点名称使用的四位十六进制后缀。
 * 参数：无
 * 返回：MAC 地址最后两个字节的大写十六进制字符串。
 */
String getMacSuffix()
{
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    char buf[10];
    sprintf(buf, "%02X%02X", (unsigned)mac[4], (unsigned)mac[5]);
    return String(buf);
}

/**
 * 功能：控制板载 LED 快速闪烁，提示设备切换模式。
 * 参数：无
 * 返回：无
 */
void flashLedQuick()
{
    for(int i=0;i<8;i++){
        digitalWrite(LED, LED_ON); delay(80);
        digitalWrite(LED, LED_OFF); delay(80);
    }
}

/* ========================= LittleFS 存储 ========================= */

/**
 * 功能：从 LittleFS 的 config.json 读取板卡、WiFi、MCP 及重试配置。
 * 参数：无
 * 返回：成功读取并解析配置返回 true，否则返回 false。
 */
bool loadConfig()
{
    File f = LittleFS.open("/config.json", "r");
    if(!f){ Serial.println("无 config.json，使用默认配置"); return false; }
    DynamicJsonDocument doc(1024);
    DeserializationError err = deserializeJson(doc, f);
    f.close();
    if(err){ Serial.print("config.json 解析失败:"); Serial.println(err.c_str()); return false; }
    boardSuffix   = doc["boardId"]   | "01";
    cfg_wifi_ssid = doc["ssid"]      | "";
    cfg_wifi_pwd  = doc["pwd"]       | "";
    cfg_mcp_token = doc["token"]     | "";
    int r = doc["wifiRetry"] | 0;
    if(r < 0) r = 0; if(r > 20) r = 20;
    cfg_wifi_retry = (uint8_t)r;
    Serial.println("已加载配置: boardId=" + boardSuffix + " wifiRetry=" + String(cfg_wifi_retry));
    return true;
}

/**
 * 功能：将当前板卡、WiFi、MCP 及重试配置写入 LittleFS 的 config.json。
 * 参数：无
 * 返回：写入成功返回 true，打开文件失败返回 false。
 */
bool saveConfig()
{
    DynamicJsonDocument doc(1024);
    doc["boardId"]   = boardSuffix;
    doc["ssid"]      = cfg_wifi_ssid;
    doc["pwd"]       = cfg_wifi_pwd;
    doc["token"]     = cfg_mcp_token;
    doc["wifiRetry"] = cfg_wifi_retry;
    File f = LittleFS.open("/config.json", "w");
    if(!f){ Serial.println("写入 config.json 失败"); return false; }
    serializeJson(doc, f);
    f.close();
    Serial.println("config.json 已保存");
    return true;
}

/**
 * 功能：从 LittleFS 的 names.json 加载 16 路通道名称。
 * 参数：无
 * 返回：无
 * 说明：文件缺失、解析失败或名称为空时使用默认通道名称。
 */
void loadNames()
{
    File f = LittleFS.open("/names.json", "r");
    if(!f){
        for(int i=0;i<16;i++) chName[i] = defaultChName[i];
        Serial.println("无 names.json，使用默认通道名");
        return;
    }
    DynamicJsonDocument doc(2048);
    DeserializationError err = deserializeJson(doc, f);
    f.close();
    if(err){
        for(int i=0;i<16;i++) chName[i] = defaultChName[i];
        Serial.println("names.json 解析失败，使用默认");
        return;
    }
    for(int i=0;i<16;i++){
        String n = doc[i] | "";
        chName[i] = (n.length()==0) ? defaultChName[i] : n;
    }
}

/**
 * 功能：将 16 路通道名称保存到 LittleFS 的 names.json。
 * 参数：无
 * 返回：写入成功返回 true，打开文件失败返回 false。
 */
bool saveNames()
{
    DynamicJsonDocument doc(2048);
    JsonArray arr = doc.to<JsonArray>();
    for(int i=0;i<16;i++) arr.add(chName[i]);
    File f = LittleFS.open("/names.json", "w");
    if(!f){ Serial.println("写入 names.json 失败"); return false; }
    serializeJson(doc, f);
    f.close();
    return true;
}

/**
 * 功能：更新并持久化单个通道名称。
 * 参数：idx 为通道索引（0~15），name 为新名称。
 * 返回：无
 * 说明：名称会去除首尾空白，空名称恢复为默认名称。
 */
void saveChName(uint8_t idx, String name)
{
    name.trim();
    if(name.length() == 0) name = defaultChName[idx];
    chName[idx] = name;
    saveNames();
}

/* ========================= 通道控制 ========================= */

/**
 * 功能：设置指定继电器通道状态，并同步 GPIO 输出与串口提示。
 * 参数：ch 为通道号（1~16），on 为是否打开。
 * 返回：无
 * 说明：通道号超出 1~16 时直接返回。
 */
void setCh(uint8_t ch, bool on) {
    if(ch < 1 || ch > 16) return;
    uint8_t idx = ch - 1;
    chState[idx] = on;
    digitalWrite(chPin[idx], on ? CH_ON : CH_OFF);
    Serial.print(chName[idx]);
    Serial.println(on ? " 打开" : " 关闭");
}
/**
 * 功能：依次打开全部 16 路继电器通道。
 * 参数：无
 * 返回：无
 */
void allChOn()  { for(int i=1;i<=16;i++) setCh(i,true);  Serial.println("全部打开"); }
/**
 * 功能：依次关闭全部 16 路继电器通道。
 * 参数：无
 * 返回：无
 */
void allChOff() { for(int i=1;i<=16;i++) setCh(i,false); Serial.println("全部关闭"); }

/* ========================= MCP 响应（统一序列化，保证 JSON 合法） ========================= */

/**
 * 功能：使用 ArduinoJson 构建统一的 MCP 成功或业务结果响应。
 * 参数：success 为执行结果，content 为响应内容。
 * 返回：包含 success 和 content 字段的 JSON 字符串。
 */
String buildMcpResponse(bool success, const String& content)
{
    DynamicJsonDocument doc(2048);
    doc["success"] = success;
    doc["content"] = content;
    String out;
    serializeJson(doc, out);
    return out;
}
/**
 * 功能：使用 ArduinoJson 构建统一的 MCP 错误响应。
 * 参数：err 为错误描述。
 * 返回：success 为 false 且包含 error 字段的 JSON 字符串。
 */
String buildMcpError(const String& err)
{
    DynamicJsonDocument doc(512);
    doc["success"] = false;
    doc["error"] = err;
    String out;
    serializeJson(doc, out);
    return out;
}

/**
 * 功能：MCP 工具回调，请求切换到 AP 配网模式。
 * 参数：params 为 MCP JSON 参数字符串，本回调不读取该参数。
 * 返回：ToolResponse，包含模式切换请求的 JSON 响应。
 * 说明：仅设置切换标志，由 loop 延时执行；已处于 AP 模式时不重复切换。
 */
WebSocketMCP::ToolResponse openAPMode(const String& params) {
    Serial.println("收到语音指令：打开配网模式");
    if(isAPMode)
    {
        return WebSocketMCP::ToolResponse(buildMcpResponse(true, "已经处于配网模式"));
    }
    triggerAP = true;
    apDelayTimer = millis();
    return WebSocketMCP::ToolResponse(buildMcpResponse(true, "收到，即将切换配网模式"));
}

/**
 * 功能：MCP 工具回调，根据指令打开或关闭指定继电器通道。
 * 参数：params 为 MCP JSON 参数字符串，包含 ch（1~16）和 state（on/off）。
 * 返回：ToolResponse，包含执行结果或参数错误的 JSON 响应。
 */
WebSocketMCP::ToolResponse chCtrl16(const String& params) {
    DynamicJsonDocument doc(256);
    DeserializationError err = deserializeJson(doc, params);
    if(err) return WebSocketMCP::ToolResponse(buildMcpError("参数解析失败"));
    int ch = doc["ch"].as<int>();
    String state = doc["state"].as<String>();
    if(ch <1 || ch>16) return WebSocketMCP::ToolResponse(buildMcpError("路号范围1~16"));
    uint8_t idx = ch - 1;
    if(state == "on") {
        setCh(ch,true);
        return WebSocketMCP::ToolResponse(buildMcpResponse(true, chName[idx]+"已打开"));
    }
    else if(state == "off") {
        setCh(ch,false);
        return WebSocketMCP::ToolResponse(buildMcpResponse(true, chName[idx]+"已关闭"));
    }
    return WebSocketMCP::ToolResponse(buildMcpError("state只能是on或者off"));
}

/**
 * 功能：MCP 工具回调，查询指定通道的名称与开关状态。
 * 参数：params 为 MCP JSON 参数字符串，包含 ch（1~16）。
 * 返回：ToolResponse，包含状态查询结果或参数错误的 JSON 响应。
 */
WebSocketMCP::ToolResponse chGetStatus16(const String& params) {
    DynamicJsonDocument doc(256);
    DeserializationError err = deserializeJson(doc, params);
    if(err) return WebSocketMCP::ToolResponse(buildMcpError("参数解析失败"));
    int ch = doc["ch"].as<int>();
    if(ch <1 || ch>16) return WebSocketMCP::ToolResponse(buildMcpError("路号范围1~16"));
    uint8_t idx = ch - 1;
    String msg = chName[idx] + "当前" + (chState[idx] ? "打开" : "关闭");
    return WebSocketMCP::ToolResponse(buildMcpResponse(true, msg));
}

/**
 * 功能：MCP 工具回调，查询全部 16 路通道的编号、名称与状态。
 * 参数：params 为 MCP JSON 参数字符串，本回调不读取该参数。
 * 返回：ToolResponse，其 content 为全部通道状态的 JSON 序列化内容。
 */
WebSocketMCP::ToolResponse chGetAllStatus(const String& params) {
    DynamicJsonDocument doc(2048);
    JsonArray arr = doc.to<JsonArray>();
    for(int i=0;i<16;i++){
        JsonObject o = arr.createNestedObject();
        o["road"] = i+1;
        o["name"] = chName[i];
        o["state"] = chState[i];
    }
    String content;
    serializeJson(doc, content);
    return WebSocketMCP::ToolResponse(buildMcpResponse(true, content));
}

/**
 * 功能：MCP 工具回调，打开全部 16 路继电器通道。
 * 参数：params 为 MCP JSON 参数字符串，本回调不读取该参数。
 * 返回：ToolResponse，包含全部打开结果的 JSON 响应。
 */
WebSocketMCP::ToolResponse chAllOn(const String& params)  { allChOn();  return WebSocketMCP::ToolResponse(buildMcpResponse(true, "全部打开")); }
/**
 * 功能：MCP 工具回调，关闭全部 16 路继电器通道。
 * 参数：params 为 MCP JSON 参数字符串，本回调不读取该参数。
 * 返回：ToolResponse，包含全部关闭结果的 JSON 响应。
 */
WebSocketMCP::ToolResponse chAllOff(const String& params) { allChOff(); return WebSocketMCP::ToolResponse(buildMcpResponse(true, "全部关闭")); }

/**
 * 功能：向 MCP 服务注册通道控制、状态查询、全开全关及配网工具。
 * 参数：无
 * 返回：无
 * 说明：工具名称包含板卡序号，用于区分多块设备。
 */
void registerMcpTools() {
    Serial.println("MCP连接成功，注册板子:" + boardSuffix);
    String t1 = "road_ctrl_16_" + boardSuffix;
    String t2 = "road_get_status_16_" + boardSuffix;
    String t3 = "road_get_all_status_16_" + boardSuffix;
    String t4 = "road_all_on_16_" + boardSuffix;
    String t5 = "road_all_off_16_" + boardSuffix;
    String t6 = "open_ap_mode_" + boardSuffix;

    mcpClient.registerTool(t1.c_str(), "控制设备，ch填1到16，state填on打开，off关闭",
        R"({"type":"object","properties":{"ch":{"type":"number","minimum":1,"maximum":16},"state":{"type":"string","enum":["on","off"]}},"required":["ch","state"]})", chCtrl16);
    mcpClient.registerTool(t2.c_str(), "查询设备状态，ch填1到16",
        R"({"type":"object","properties":{"ch":{"type":"number","minimum":1,"maximum":16}},"required":["ch"]})", chGetStatus16);
    mcpClient.registerTool(t3.c_str(), "一次性查询所有设备状态和名称",
        R"({"type":"object","properties":{},"required":[]})", chGetAllStatus);
    mcpClient.registerTool(t4.c_str(), "全部打开",
        R"({"type":"object","properties":{},"required":[]})", chAllOn);
    mcpClient.registerTool(t5.c_str(), "全部关闭",
        R"({"type":"object","properties":{},"required":[]})", chAllOff);
    mcpClient.registerTool(t6.c_str(), "打开配网热点模式，等同于长按IO0",
        R"({"type":"object","properties":{},"required":[]})", openAPMode);
}

/**
 * 功能：处理 MCP 连接状态变化，并在连接成功后注册工具。
 * 参数：connected 表示当前是否已连接。
 * 返回：无
 * 说明：首次连接必注册工具，后续注册带 1 秒防抖。
 */
void onConnectionStatus(bool connected) {
    mcpOnline = connected;
    if(connected) {
        if(!mcpToolsRegistered || millis() - lastMcpRegister > 1000) {   // 首次必注册，之后1秒防抖
            mcpToolsRegistered = true;
            lastMcpRegister = millis();
            registerMcpTools();
        }
        Serial.println("MCP在线");
    } else {
        Serial.println("MCP断开");
    }
}

/**
 * 功能：使用配置的 Token 启动 MCP WebSocket 连接。
 * 参数：无
 * 返回：无
 * 说明：记录本次启动时间，供离线重连节流使用。
 */
void mcpBegin()
{
    mcpLastBegin = millis();
    String mcpUrl = "wss://api.xiaozhi.me/mcp/?token=" + cfg_mcp_token;
    mcpClient.begin(mcpUrl.c_str(), onConnectionStatus);
}

/* ========================= Web 页面（SandColor 2026 规范） ========================= */
/* 规范要点：背景 #F4F6FA + 两团光斑；白卡片 + 顶部4px G1渐变条；主色 #B30008；
   文字 #18202F/#5B6577/#929CAD；按钮高40px圆角7px字重600；输入框高38px圆角8px聚焦光环。
   颜色全部取自《Web色彩规范2026版》色表。 */

const char* htmlConfig = R"HTML(
<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1.0">
<meta http-equiv="Cache-Control" content="no-cache, no-store, must-revalidate">
<title>16路继电器配网控制台</title>
<style>
:root{--c-bg:#F4F6FA;--c-panel:#FFFFFF;--c-line:#E3E7EE;--c-line-strong:#CDD4E0;--c-text-1:#18202F;--c-text-2:#5B6577;--c-text-3:#929CAD;--c-primary-900:#B30008;--c-primary-800:#96000A;--c-primary-600:#E01B1B;--c-primary-tint-05:#FDF2F2;--c-primary-border:#F6D5D5;--c-success:#0F766E;--c-error:#BE123C;--c-fill-soft:#F5F7FA;--c-fill-soft-2:#EAEDF3;--g1-bar:linear-gradient(90deg,#B30008 0%,#E01B1B 100%);--r-card:14px;--r-btn:7px;--r-ctl:8px;--ease:cubic-bezier(.2,.8,.2,1)}
*{box-sizing:border-box;margin:0;padding:0;font-family:"Microsoft YaHei","PingFang SC",system-ui,sans-serif}
body{background:radial-gradient(900px 420px at 12% -8%,rgba(225,29,72,.10),transparent 60%),radial-gradient(760px 380px at 92% 4%,rgba(15,118,110,.10),transparent 62%),var(--c-bg);background-attachment:fixed;min-height:100vh;padding:18px 14px 40px;color:var(--c-text-2)}
.card{max-width:460px;margin:0 auto;background:var(--c-panel);border:1px solid var(--c-line);border-radius:var(--r-card);box-shadow:0 2px 6px rgba(20,28,44,.04);overflow:hidden}
.card-bar{height:4px;background:var(--g1-bar);opacity:.92}
.card-bd{padding:22px 22px 24px}
h2{font-size:20px;font-weight:700;color:var(--c-text-1);text-align:center;letter-spacing:.2px;margin-bottom:4px}
.sub{text-align:center;font-size:12px;color:var(--c-text-3);margin-bottom:18px;line-height:1.7}
.field{margin-bottom:14px}
.field-lb{display:block;margin-bottom:6px;color:var(--c-text-2);font-size:13px;font-weight:600}
.field-lb .tip{color:var(--c-text-3);font-weight:400;font-size:11px;margin-left:6px}
input,select{width:100%;height:38px;padding:0 12px;border:1px solid var(--c-line);border-radius:var(--r-ctl);background:#fff;font-size:14px;color:var(--c-text-1);transition:border-color .2s var(--ease),box-shadow .2s var(--ease)}
input::placeholder{color:var(--c-text-3)}
input:hover,select:hover{border-color:var(--c-line-strong)}
input:focus,select:focus{outline:none;border-color:var(--c-primary-900);box-shadow:0 0 0 3px rgba(224,27,27,.14)}
.btn{display:inline-flex;align-items:center;justify-content:center;gap:8px;height:40px;width:100%;padding:0 16px;border:1px solid transparent;border-radius:var(--r-btn);font-family:inherit;font-size:14px;font-weight:600;color:#fff;background:var(--c-primary-900);cursor:pointer;transition:background .2s var(--ease),box-shadow .2s var(--ease),transform .2s var(--ease)}
.btn:hover{background:var(--c-primary-600);box-shadow:0 4px 12px rgba(179,0,8,.28);transform:translateY(-1px)}
.btn:active{background:var(--c-primary-800);transform:translateY(0)}
.btn:disabled{background:var(--c-fill-soft-2);color:var(--c-text-3);border-color:var(--c-line);box-shadow:none;cursor:not-allowed;transform:none}
.btn--secondary{background:#fff;color:var(--c-text-1);border-color:var(--c-line);box-shadow:0 1px 2px rgba(20,28,44,.04)}
.btn--secondary:hover{background:var(--c-fill-soft);border-color:var(--c-line-strong);box-shadow:0 1px 2px rgba(20,28,44,.04);transform:none}
.btn--danger{background:var(--c-error)}
.btn--danger:hover{box-shadow:0 4px 12px rgba(190,18,60,.26)}
.btn--blue{background:#4C8DF6}
.btn--blue:hover:enabled{background:#3D7DE0;box-shadow:0 4px 12px rgba(76,141,246,.28)}
.btn--blue:active:enabled{background:#3A72CE;transform:translateY(0)}
.btn--sm{height:32px;font-size:13px}
.btn-row{display:grid;grid-template-columns:1fr 1fr;gap:10px;margin-top:10px}
.foot{text-align:center;margin-top:18px;color:var(--c-text-3);font-size:12px}
.scan-box{margin-bottom:14px;border:1px dashed var(--c-line-strong);border-radius:10px;padding:10px;background:var(--c-fill-soft)}
.scan-list{max-height:170px;overflow-y:auto;margin-top:8px;display:flex;flex-direction:column;gap:4px}
.scan-item{display:flex;align-items:center;gap:8px;padding:7px 10px;background:#fff;border:1px solid var(--c-line);border-radius:8px;cursor:pointer;font-size:13px;transition:background .16s,border-color .16s}
.scan-item:hover{background:var(--c-primary-tint-05);border-color:var(--c-primary-border)}
.scan-item .ssid{flex:1;color:var(--c-text-1);font-weight:600;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.scan-item .rssi{font-size:11px;color:var(--c-text-3);font-variant-numeric:tabular-nums}
.scan-item .lock{font-size:11px;color:var(--c-text-3)}
.scan-empty{text-align:center;font-size:12px;color:var(--c-text-3);padding:10px 0}
.quick{display:grid;grid-template-columns:1fr 1fr;gap:10px;margin-bottom:14px}
</style>
</head>
<body>
<div class="card">
  <div class="card-bar"></div>
  <div class="card-bd">
    <h2>16路继电器配网控制台</h2>
    <div class="sub">长按IO0两秒进去配网模式；多块板子要改序号；可设置WIFI连接失败重试次数，失败后自动进入配网模式可手动控制</div>
    <div class="quick">
      <button class="btn btn--secondary btn--sm" onclick="location.href='/control'">手动控制</button>
      <button class="btn btn--secondary btn--sm" onclick="location.href='/rename'">修改名称</button>
    </div>
    <div class="scan-box">
      <button class="btn btn--sm" id="scanBtn" onclick="doScan()">扫描附近 WiFi</button>
      <div class="scan-list" id="scanList"><div class="scan-empty">点击上方按钮扫描，点击列表项可自动填入</div></div>
    </div>
    <div class="field">
      <label class="field-lb">板子序号</label>
      <select id="boardSel">
        <option value="01">01</option><option value="02">02</option><option value="03">03</option>
        <option value="04">04</option><option value="05">05</option><option value="06">06</option>
        <option value="07">07</option><option value="08">08</option><option value="09">09</option>
        <option value="10">10</option>
      </select>
    </div>
    <div class="field">
      <label class="field-lb">WiFi 名称</label>
      <input type="text" id="ssidInput" placeholder="请输入或从上方扫描选择">
    </div>
    <div class="field">
      <label class="field-lb">WiFi 密码</label>
      <input type="text" id="pwdInput" placeholder="请输入 WiFi 密码">
    </div>
    <div class="field">
      <label class="field-lb">MCP Token</label>
      <input type="text" id="tokenInput" placeholder="小智分配的 token，可粘贴完整 wss 链接">
    </div>
    <div class="field">
      <label class="field-lb">连接失败重试次数<span class="tip">0 = 只连 WiFi 不开放热点；1~20 = 失败 N 次后开放热点兜底</span></label>
      <input type="number" id="retryInput" min="0" max="20" value="0">
    </div>
    <button class="btn btn--blue" id="saveBtn" disabled>保存并重启</button>
    <button class="btn btn--danger" id="exitBtn" style="margin-top:10px">退出配网模式</button>
    <div class="foot" id="bootInfo"></div>
    <div class="foot">Mtools.taobao.com</div>
  </div>
</div>
<script>
const saveBtn=document.getElementById('saveBtn');
const MASK='********';          // 已存敏感项的占位星号，不代表真实内容
let hasPwd=false,hasToken=false;
function maskSaved(id){const el=document.getElementById(id);el.value=MASK;el.dataset.masked='1';}
function bindMasked(id){
  const el=document.getElementById(id);
  el.addEventListener('focus',function(){if(el.dataset.masked==='1'){el.value='';el.dataset.masked='';}});
  el.addEventListener('input',function(){if(el.dataset.masked==='1')el.dataset.masked='';});
}
bindMasked('pwdInput');bindMasked('tokenInput');
function fieldVal(id){const el=document.getElementById(id);return el.dataset.masked==='1'?'':el.value;}
function checkInput(){
  const ssid=document.getElementById('ssidInput').value.trim();
  // 星号只是“已存”占位，不算已填写；必须重新输入真实内容才允许保存
  const pwd=fieldVal('pwdInput').trim();
  const token=fieldVal('tokenInput').trim();
  saveBtn.disabled=!(ssid&&pwd&&token);
}
['ssidInput','pwdInput','tokenInput'].forEach(id=>document.getElementById(id).addEventListener('input',checkInput));
async function loadCfg(){
  try{
    const res=await fetch('/getconfig');const cfg=await res.json();
    document.getElementById('boardSel').value=cfg.boardId||'01';
    document.getElementById('ssidInput').value=cfg.ssid||'';
    document.getElementById('retryInput').value=(cfg.wifiRetry!==undefined)?cfg.wifiRetry:0;
    document.getElementById('bootInfo').textContent='上次复位：'+(cfg.boot||'-')+'；剩余内存：'+(cfg.heap||'-')+' 字节';
    hasPwd=!!cfg.hasPwd;hasToken=!!cfg.hasToken;
    if(hasPwd)maskSaved('pwdInput');       // 已存密码：只显示星号，不回读真实值
    if(hasToken)maskSaved('tokenInput');   // 已存 Token：只显示星号，不回读真实值
  }catch(e){}
  checkInput();
}
function doScan(){
  const btn=document.getElementById('scanBtn');const list=document.getElementById('scanList');
  btn.disabled=true;btn.textContent='扫描中…';
  list.innerHTML='<div class="scan-empty">正在扫描，请稍候…</div>';
  fetch('/scan').then(r=>r.json()).then(s=>{
    if(!s.ok){btn.disabled=false;btn.textContent='扫描附近 WiFi';list.innerHTML='<div class="scan-empty">'+(s.msg||'扫描不可用')+'</div>';return;}
    let tries=0;
    const timer=setInterval(()=>{
      tries++;
      fetch('/scanresult').then(r=>r.json()).then(d=>{
        if(d.ready){
          clearInterval(timer);btn.disabled=false;btn.textContent='重新扫描';
          if(d.count===0){list.innerHTML='<div class="scan-empty">未扫描到 WiFi，请手动输入</div>';return;}
          list.innerHTML='';
          for(let i=0;i<d.list.length;i++){
            const it=d.list[i];const div=document.createElement('div');div.className='scan-item';
            div.innerHTML='<span class="ssid"></span><span class="rssi">'+it.rssi+'dBm</span><span class="lock">'+(it.enc?'🔒':'')+'</span>';
            div.querySelector('.ssid').textContent=it.ssid||'(隐藏网络)';
            div.onclick=()=>{document.getElementById('ssidInput').value=it.ssid;checkInput();};
            list.appendChild(div);
          }
        }else if(tries>=30){
          clearInterval(timer);btn.disabled=false;btn.textContent='重新扫描';
          list.innerHTML='<div class="scan-empty">扫描超时，请重试</div>';
        }
      }).catch(()=>{clearInterval(timer);btn.disabled=false;btn.textContent='重新扫描';});
    },600);
  }).catch(()=>{btn.disabled=false;btn.textContent='扫描附近 WiFi';list.innerHTML='<div class="scan-empty">扫描请求失败</div>';});
}
saveBtn.onclick=()=>{
  const xhr=new XMLHttpRequest();
  const params='boardId='+encodeURIComponent(document.getElementById('boardSel').value)+
    '&ssid='+encodeURIComponent(document.getElementById('ssidInput').value)+
    '&pwd='+encodeURIComponent(fieldVal('pwdInput'))+
    '&token='+encodeURIComponent(fieldVal('tokenInput'))+
    '&wifiRetry='+encodeURIComponent(document.getElementById('retryInput').value);
  xhr.open('POST','/save',true);
  xhr.setRequestHeader('Content-Type','application/x-www-form-urlencoded');
  xhr.onload=function(){try{const ret=JSON.parse(xhr.responseText);if(ret.ok){alert('已保存，重启中');location.reload();}else{alert(ret.msg||'保存失败');}}catch(e){alert('保存失败');}};
  xhr.send(params);
};
document.getElementById('exitBtn').onclick=()=>{fetch('/exitap').then(()=>{alert('退出配网，重连WIFI');location.reload();});};
loadCfg();
</script>
</body>
</html>
)HTML";

const char* htmlControl = R"HTML(
<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1.0">
<meta http-equiv="Cache-Control" content="no-cache, no-store, must-revalidate">
<title>16通道手动控制</title>
<style>
:root{--c-bg:#F4F6FA;--c-panel:#FFFFFF;--c-line:#E3E7EE;--c-line-strong:#CDD4E0;--c-text-1:#18202F;--c-text-2:#5B6577;--c-text-3:#929CAD;--c-primary-900:#B30008;--c-primary-800:#96000A;--c-primary-600:#E01B1B;--c-primary-tint-05:#FDF2F2;--c-success:#0F766E;--c-error:#BE123C;--c-fill-soft:#F5F7FA;--c-fill-soft-2:#EAEDF3;--g1-bar:linear-gradient(90deg,#B30008 0%,#E01B1B 100%);--r-card:14px;--r-btn:7px;--ease:cubic-bezier(.2,.8,.2,1)}
*{box-sizing:border-box;margin:0;padding:0;font-family:"Microsoft YaHei","PingFang SC",system-ui,sans-serif}
body{background:radial-gradient(900px 420px at 12% -8%,rgba(225,29,72,.10),transparent 60%),radial-gradient(760px 380px at 92% 4%,rgba(15,118,110,.10),transparent 62%),var(--c-bg);background-attachment:fixed;min-height:100vh;padding:18px 14px 40px;color:var(--c-text-2)}
.card{max-width:520px;margin:0 auto;background:var(--c-panel);border:1px solid var(--c-line);border-radius:var(--r-card);box-shadow:0 2px 6px rgba(20,28,44,.04);overflow:hidden}
.card-bar{height:4px;background:var(--g1-bar);opacity:.92}
.card-bd{padding:20px}
h2{font-size:20px;font-weight:700;color:var(--c-text-1);text-align:center;letter-spacing:.2px;margin-bottom:4px}
.sub{text-align:center;font-size:12px;color:var(--c-text-3);margin-bottom:16px;line-height:1.7}
.grid{display:grid;grid-template-columns:1fr 1fr;gap:9px;margin:14px 0}
.ch-btn{padding:13px 6px;border:1px solid var(--c-line);border-radius:9px;font-size:13px;font-weight:600;color:var(--c-text-2);background:#fff;cursor:pointer;white-space:normal;line-height:1.35;text-align:center;transition:background .2s var(--ease),border-color .2s var(--ease),box-shadow .2s var(--ease),transform .2s var(--ease)}
.ch-btn:hover{border-color:var(--c-line-strong);box-shadow:0 2px 6px rgba(20,28,44,.06)}
.ch-btn .road{display:block;font-size:10px;color:var(--c-text-3);font-weight:400;margin-bottom:3px;letter-spacing:.5px}
.ch-btn.on{background:#4C8DF6;color:#fff;border-color:#4C8DF6;box-shadow:0 2px 6px rgba(76,141,246,.26)}
.ch-btn.on .road{color:rgba(255,255,255,.85)}
.ch-btn.on:hover{background:#3D7DE0}
.btn-row{display:grid;grid-template-columns:1fr 1fr;gap:9px;margin-top:9px}
.btn{display:inline-flex;align-items:center;justify-content:center;gap:6px;height:38px;padding:0 14px;border:1px solid transparent;border-radius:var(--r-btn);font-family:inherit;font-size:13px;font-weight:600;color:#fff;background:var(--c-primary-900);cursor:pointer;transition:background .2s var(--ease),box-shadow .2s var(--ease),transform .2s var(--ease)}
.btn:hover{transform:translateY(-1px)}
.btn--success{background:var(--c-success)}.btn--success:hover{box-shadow:0 4px 12px rgba(15,118,110,.24)}
.btn--danger{background:var(--c-error)}.btn--danger:hover{box-shadow:0 4px 12px rgba(190,18,60,.26)}
.btn--secondary{background:#fff;color:var(--c-text-1);border-color:var(--c-line);box-shadow:0 1px 2px rgba(20,28,44,.04)}
.btn--secondary:hover{background:var(--c-fill-soft);border-color:var(--c-line-strong);transform:none}
.foot{text-align:center;margin-top:16px;color:var(--c-text-3);font-size:12px}
</style>
</head>
<body>
<div class="card">
  <div class="card-bar"></div>
  <div class="card-bd">
    <h2>16通道手动控制</h2>
    <div class="sub">点击通道切换开/关，操作后即时刷新状态</div>
    <div class="grid" id="grid"></div>
    <div class="btn-row">
      <button class="btn btn--success" onclick="allOn()">全部打开</button>
      <button class="btn btn--danger" onclick="allOff()">全部关闭</button>
    </div>
    <div class="btn-row">
      <button class="btn btn--secondary" onclick="location.href='/rename'">修改名称</button>
      <button class="btn btn--secondary" onclick="location.href='/'">返回配网页</button>
    </div>
  </div>
</div>
<script>
let cur=[];
function buildGrid(){
  const g=document.getElementById('grid');g.innerHTML='';
  for(let i=0;i<16;i++){
    const b=document.createElement('button');b.className='ch-btn';
    b.onclick=()=>setCh(i+1,!cur[i].state);
    g.appendChild(b);
  }
}
function paint(i,d,on){
  const b=document.getElementById('grid').children[i];if(!b)return;
  const html='<span class="road">通道 '+(i+1)+'</span>'+d[i].name+'<br>'+(on?'开':'关');
  if(b._h!==html){b._h=html;b.className='ch-btn'+(on?' on':'');b.innerHTML=html;}
}
function render(d){
  cur=d;const g=document.getElementById('grid');
  if(g.children.length!==16)buildGrid();
  for(let i=0;i<16;i++)paint(i,d,!!d[i].state);
}
function refresh(){
  fetch('/getstate').then(r=>r.json()).then(render).catch(()=>{});
}
function setCh(ch,st){
  const on=!!st;
  if(cur[ch-1]){cur[ch-1].state=on;paint(ch-1,cur,on);}
  fetch('/set?ch='+ch+'&st='+(on?1:0)).catch(()=>{});
}
function allOn(){fetch('/all?st=1').then(()=>{for(let i=0;i<16;i++){if(cur[i])cur[i].state=true;paint(i,cur,true);}}).catch(()=>{});}
function allOff(){fetch('/all?st=0').then(()=>{for(let i=0;i<16;i++){if(cur[i])cur[i].state=false;paint(i,cur,false);}}).catch(()=>{});}
refresh();
setInterval(refresh,5000);
</script>
</body>
</html>
)HTML";

const char* htmlRename = R"HTML(
<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1.0">
<meta http-equiv="Cache-Control" content="no-cache, no-store, must-revalidate">
<title>修改通道名称</title>
<style>
:root{--c-bg:#F4F6FA;--c-panel:#FFFFFF;--c-line:#E3E7EE;--c-line-strong:#CDD4E0;--c-text-1:#18202F;--c-text-2:#5B6577;--c-text-3:#929CAD;--c-primary-900:#B30008;--c-primary-800:#96000A;--c-primary-600:#E01B1B;--c-fill-soft:#F5F7FA;--c-fill-soft-2:#EAEDF3;--g1-bar:linear-gradient(90deg,#B30008 0%,#E01B1B 100%);--r-card:14px;--r-btn:7px;--r-ctl:8px;--ease:cubic-bezier(.2,.8,.2,1)}
*{box-sizing:border-box;margin:0;padding:0;font-family:"Microsoft YaHei","PingFang SC",system-ui,sans-serif}
body{background:radial-gradient(900px 420px at 12% -8%,rgba(225,29,72,.10),transparent 60%),radial-gradient(760px 380px at 92% 4%,rgba(15,118,110,.10),transparent 62%),var(--c-bg);background-attachment:fixed;min-height:100vh;padding:18px 14px 40px;color:var(--c-text-2)}
.card{max-width:520px;margin:0 auto;background:var(--c-panel);border:1px solid var(--c-line);border-radius:var(--r-card);box-shadow:0 2px 6px rgba(20,28,44,.04);overflow:hidden}
.card-bar{height:4px;background:var(--g1-bar);opacity:.92}
.card-bd{padding:20px}
h2{font-size:20px;font-weight:700;color:var(--c-text-1);text-align:center;letter-spacing:.2px;margin-bottom:4px}
.sub{text-align:center;font-size:12px;color:var(--c-text-3);margin-bottom:16px;line-height:1.7}
.form-box{display:grid;grid-template-columns:1fr 1fr;gap:9px}
.field{display:flex;flex-direction:column;gap:4px}
.field-lb{font-size:11px;color:var(--c-text-3);font-weight:600}
input{width:100%;height:34px;padding:0 10px;border:1px solid var(--c-line);border-radius:var(--r-ctl);background:#fff;font-size:13px;color:var(--c-text-1);transition:border-color .2s var(--ease),box-shadow .2s var(--ease)}
input::placeholder{color:var(--c-text-3)}
input:hover{border-color:var(--c-line-strong)}
input:focus{outline:none;border-color:var(--c-primary-900);box-shadow:0 0 0 3px rgba(224,27,27,.14)}
.btn{display:inline-flex;align-items:center;justify-content:center;gap:6px;height:40px;width:100%;padding:0 14px;border:1px solid transparent;border-radius:var(--r-btn);font-family:inherit;font-size:14px;font-weight:600;color:#fff;background:var(--c-primary-900);cursor:pointer;transition:background .2s var(--ease),box-shadow .2s var(--ease),transform .2s var(--ease)}
.btn:hover{background:var(--c-primary-600);box-shadow:0 4px 12px rgba(179,0,8,.28);transform:translateY(-1px)}
.btn:active{background:var(--c-primary-800);transform:translateY(0)}
.btn--secondary{background:#fff;color:var(--c-text-1);border-color:var(--c-line);box-shadow:0 1px 2px rgba(20,28,44,.04)}
.btn--secondary:hover{background:var(--c-fill-soft);border-color:var(--c-line-strong);transform:none}
.btn--success{background:#0F766E}
.btn--success:hover{background:#0F766E;box-shadow:0 4px 12px rgba(15,118,110,.24)}
.btn--danger{background:#BE123C}
.btn--danger:hover{background:#BE123C;box-shadow:0 4px 12px rgba(190,18,60,.26)}
.btn-row{display:grid;grid-template-columns:1fr 1fr;gap:9px;margin-top:16px}
</style>
</head>
<body>
<div class="card">
  <div class="card-bar"></div>
  <div class="card-bd">
    <h2>修改通道名称</h2>
    <div class="sub">自定义 16 路通道名称，留空将恢复默认名称<br>「恢复默认」只把名称填回第一路~第十六路，需再点保存才写入设备</div>
    <div class="form-box" id="formBox"></div>
    <div class="btn-row">
      <button class="btn btn--success" onclick="saveAll()">保存名称</button>
      <button class="btn btn--danger" onclick="resetNames()">恢复默认</button>
    </div>
    <div class="btn-row" style="margin-top:9px">
      <button class="btn btn--secondary" onclick="location.href='/control'">返回控制页</button>
      <button class="btn btn--secondary" onclick="location.href='/'">返回配网页</button>
    </div>
  </div>
</div>
<script>
const DEF_NAMES=['第一路','第二路','第三路','第四路','第五路','第六路','第七路','第八路','第九路','第十路','第十一路','第十二路','第十三路','第十四路','第十五路','第十六路'];
function resetNames(){
  // 只回填输入框，不写设备；要生效需再点“保存全部名称”
  for(let i=0;i<16;i++){const el=document.getElementById('n'+i);if(el)el.value=DEF_NAMES[i];}
}
function load(){
  fetch('/getstate').then(r=>r.json()).then(d=>{
    const box=document.getElementById('formBox');box.innerHTML='';
    for(let i=0;i<16;i++){
      const div=document.createElement('div');div.className='field';
      div.innerHTML='<label class="field-lb">通道 '+(i+1)+'</label><input type="text" id="n'+i+'" maxlength="20">';
      box.appendChild(div);
      document.getElementById('n'+i).value=d[i].name;
    }
  });
}
function saveAll(){
  let arr=[];
  for(let i=0;i<16;i++){arr.push(document.getElementById('n'+i).value.trim());}
  const fd=new FormData();fd.append('json',JSON.stringify(arr));
  const xhr=new XMLHttpRequest();xhr.open('POST','/savename',true);
  xhr.onload=function(){try{const ret=JSON.parse(xhr.responseText);if(ret.ok){alert('保存成功');location.href='/control';}else{alert('保存失败');}}catch(e){alert('保存失败');}};
  xhr.send(fd);
}
load();
</script>
</body>
</html>
)HTML";

/* ========================= Web 请求处理 ========================= */

/**
 * 功能：发送带禁用缓存响应头的 HTTP 200 响应。
 * 参数：type 为响应内容类型，body 为响应正文。
 * 返回：无
 */
void sendNoCache(const String& type, const String& body) {
  webServer.sendHeader("Cache-Control", "no-cache, no-store, must-revalidate");
  webServer.sendHeader("Pragma", "no-cache");
  webServer.sendHeader("Expires", "0");
  webServer.send(200, type, body);
}

/**
 * 功能：处理配网首页请求并返回页面。
 * 参数：无
 * 返回：无
 */
void handleRoot() {
    sendNoCache("text/html", htmlConfig);
}
/**
 * 功能：处理手动控制页面请求并返回对应 HTML。
 * 参数：无
 * 返回：无
 */
void handleControlPage()   { sendNoCache("text/html", htmlControl); }
/**
 * 功能：处理通道改名页面请求并返回对应 HTML。
 * 参数：无
 * 返回：无
 */
void handleRenamePage()    { sendNoCache("text/html", htmlRename); }

/**
 * 功能：以 JSON 返回板卡序号、已保存的 WiFi 名称和重试次数配置。
 * 参数：无
 * 返回：无
 * 说明：WiFi 密码和 MCP Token 属于敏感配置，不通过此接口回读。
 */
/**
 * 功能：把本次开机的复位原因转成中文说明。
 * 参数：无
 * 返回：复位原因文字。
 */
const char* resetReasonText() {
    switch(esp_reset_reason()) {
        case ESP_RST_POWERON:   return "上电复位";
        case ESP_RST_EXT:       return "外部复位";
        case ESP_RST_SW:        return "软件重启";
        case ESP_RST_PANIC:     return "异常崩溃";
        case ESP_RST_INT_WDT:   return "中断看门狗";
        case ESP_RST_TASK_WDT:  return "任务看门狗";
        case ESP_RST_WDT:       return "看门狗";
        case ESP_RST_DEEPSLEEP: return "深睡唤醒";
        case ESP_RST_BROWNOUT:  return "电压跌落";
        default:                return "未知";
    }
}

void handleGetConfig()
{
    DynamicJsonDocument doc(1024);
    doc["boardId"]   = boardSuffix;
    String bootStr = resetReasonText();
    bootStr += bootSrcText;
    doc["boot"]      = bootStr;
    doc["heap"]      = ESP.getFreeHeap();
    doc["ssid"]      = cfg_wifi_ssid;
    doc["wifiRetry"] = cfg_wifi_retry;
    // 只告诉前端“是否已存”，不回读真实内容；前端据此在输入框显示星号占位
    doc["hasPwd"]    = (cfg_wifi_pwd.length() > 0);
    doc["hasToken"]  = (cfg_mcp_token.length() > 0);
    String out; serializeJson(doc, out);
    sendNoCache("application/json", out);
}

/**
 * 功能：处理退出配网请求，安排设备切回 STA 模式。
 * 参数：无
 * 返回：无
 * 说明：仅设置 triggerSTA 和延时计时，由 loop 执行实际切换。
 */
void handleExitAP()
{
    webServer.send(200, "text/plain", "ok");
    triggerSTA = true;        // 不在 handleClient 栈内切换，交给 loop 顶层执行
    staDelayTimer = millis();
}

/**
 * 功能：保存请求中的板卡、WiFi、MCP 与重试配置，随后重启设备。
 * 参数：无
 * 返回：无
 * 说明：响应后关闭 LittleFS 并重启；重试次数限制在 0~20。
 */
void handleSave()
{
    String boardId  = webServer.arg("boardId");
    String ssid     = webServer.arg("ssid");
    String pwd      = webServer.arg("pwd");
    String token    = webServer.arg("token");
    String retryStr = webServer.arg("wifiRetry");
    token.trim();
    if(token.startsWith("wss://"))
    {
        int q = token.indexOf("token=");
        if(q > 0) token = token.substring(q + 6);
    }
    int retry = retryStr.toInt();
    if(retry < 0) retry = 0; if(retry > 20) retry = 20;

    boardSuffix     = boardId;
    cfg_wifi_ssid   = ssid;
    // 前端对已存的密码/Token 显示星号占位，未改动时提交空值 -> 保留原值；非空才覆盖
    if(pwd.length() > 0)   cfg_wifi_pwd  = pwd;
    if(token.length() > 0) cfg_mcp_token = token;
    cfg_wifi_retry  = (uint8_t)retry;
    saveConfig();

    webServer.send(200, "application/json", "{\"ok\":true}");
    bootSrcFlag = BOOTSRC_MAGIC | BOOTSRC_SAVE;
    delay(600);
    LittleFS.end();
    ESP.restart();
}

/**
 * 功能：解析请求中的 16 路名称，更新并保存通道名称。
 * 参数：无
 * 返回：无
 * 说明：空名称恢复为默认名称；保存后不关闭 LittleFS，可重复保存。
 */
void handleSaveName()
{
    Serial.println("收到改名请求");
    String body = webServer.arg("json");
    DynamicJsonDocument doc(2048);
    DeserializationError err = deserializeJson(doc, body);
    if(err) {
        Serial.print("JSON解析失败:"); Serial.println(err.c_str());
        webServer.send(200, "application/json", "{\"ok\":false}");
        return;
    }
    for(int i=0;i<16;i++){
        String n = doc[i] | "";
        n.trim();
        if(n.length() == 0) n = defaultChName[i];
        chName[i] = n;
    }
    saveNames();   // 不关闭 LittleFS，保证可重复保存
    webServer.send(200, "application/json", "{\"ok\":true}");
    Serial.println("16路名称保存完成");
}

/**
 * 功能：处理单路控制请求，按 ch 和 st 参数设置通道状态。
 * 参数：无
 * 返回：无
 */
void handleSetCh()
{
    int ch = webServer.arg("ch").toInt();
    int st = webServer.arg("st").toInt();
    setCh(ch, st==1);
    webServer.send(200, "text/plain", "ok");
}
/**
 * 功能：处理全开或全关请求，按 st 参数控制全部通道。
 * 参数：无
 * 返回：无
 */
void handleAll()
{
    int st = webServer.arg("st").toInt();
    if(st==1) allChOn(); else allChOff();
    webServer.send(200, "text/plain", "ok");
}
/**
 * 功能：以 JSON 数组返回全部通道的编号、名称与当前状态。
 * 参数：无
 * 返回：无
 */
void handleGetState()
{
    DynamicJsonDocument doc(4096);
    JsonArray arr = doc.to<JsonArray>();
    for(int i=0;i<16;i++){
        JsonObject o = arr.createNestedObject();
        o["road"] = i+1;
        o["name"] = chName[i];
        o["state"] = chState[i];
    }
    String out; serializeJson(doc, out);
    sendNoCache("application/json", out);
}

/**
 * 功能：在 AP 模式下启动附近 WiFi 的异步扫描。
 * 参数：无
 * 返回：无
 * 说明：扫描不阻塞请求处理，结果由 processScan 回收并缓存。
 */
void handleScan()
{
    if(!isAPMode) {
        webServer.send(200, "application/json", "{\"ok\":false,\"msg\":\"STA模式无需扫描\"}");
        return;
    }
    scanReady = false; scanCount = 0; scanRunning = false;
    WiFi.scanDelete();
    // AP 模式下异步扫描偶发失败，改为同步扫描（每信道 120ms），结果稳定
    int n = WiFi.scanNetworks(false, true, false, 120);
    if(n > 0){
        scanCount = (uint8_t)(n > MAX_SCAN ? MAX_SCAN : n);
        for(uint8_t i = 0; i < scanCount; i++){
            scanSsids[i] = WiFi.SSID(i);
            scanRssis[i] = WiFi.RSSI(i);
            scanEncs[i]  = WiFi.encryptionType(i);
        }
    }
    scanReady = true;
    WiFi.scanDelete();
    Serial.print("扫描完成，共 "); Serial.println(scanCount);
    webServer.send(200, "application/json", (n >= 0) ? "{\"ok\":true}" : "{\"ok\":false}");
}

/**
 * 功能：以 JSON 返回异步扫描完成状态及已缓存的 WiFi 列表。
 * 参数：无
 * 返回：无
 */
void handleScanResult()
{
    DynamicJsonDocument doc(2048);
    doc["ready"] = scanReady;
    doc["count"] = scanCount;
    JsonArray arr = doc.createNestedArray("list");
    for(uint8_t i=0;i<scanCount;i++){
        JsonObject o = arr.createNestedObject();
        o["ssid"] = scanSsids[i];
        o["rssi"] = scanRssis[i];
        o["enc"]  = (scanEncs[i] != WIFI_AUTH_OPEN);
    }
    String out; serializeJson(doc, out);
    sendNoCache("application/json", out);
}

/**
 * 功能：处理未匹配路由的 HTTP 请求。
 * 参数：无
 * 返回：无
 * 说明：AP 模式重定向到配网首页以实现 captive portal，其他模式返回 404。
 */
void handleNotFound()
{
    if(isAPMode) {
        // captive portal：仅 AP 模式把未知请求导向配网页
        webServer.sendHeader("Location", String("http://") + WiFi.softAPIP().toString(), true);
        webServer.sendHeader("Connection", "close");
        webServer.sendHeader("Cache-Control", "no-cache");
        webServer.send(302, "text/plain", "");
        webServer.client().stop();
    } else {
        webServer.send(404, "text/plain", "Not Found");
    }
}

/* ========================= 网络服务管理（路由单一注册 + 切换清理） ========================= */

/**
 * 功能：集中注册全部 Web 页面、数据接口及未匹配路由处理器。
 * 参数：无
 * 返回：无
 * 说明：仅在 setup 中注册一次，网络服务停止或重启不会重复注册。
 */
void registerWebRoutes()
{
    webServer.on("/", handleRoot);
    webServer.on("/getconfig", handleGetConfig);
    webServer.on("/control", handleControlPage);
    webServer.on("/rename", handleRenamePage);
    webServer.on("/exitap", handleExitAP);
    webServer.on("/save", HTTP_POST, handleSave);
    webServer.on("/savename", HTTP_POST, handleSaveName);
    webServer.on("/set", handleSetCh);
    webServer.on("/all", handleAll);
    webServer.on("/getstate", handleGetState);
    webServer.on("/scan", handleScan);
    webServer.on("/scanresult", handleScanResult);
    webServer.onNotFound(handleNotFound);
}

/**
 * 功能：停止 Web 服务器和 DNS 服务器，供网络模式切换前清理服务。
 * 参数：无
 * 返回：无
 */
void stopNetworkServices()
{
    webServer.stop();
    dnsServer.stop();
}

/* ========================= WiFi 连接与模式切换 ========================= */

/**
 * 功能：处理 WiFi 连接成功事件，恢复 Web 服务并启动 MCP。
 * 参数：无
 * 返回：无
 * 说明：重置重连状态；Web 路由沿用 setup 中的单次注册。
 */
void onWifiConnected()
{
    Serial.println("WiFi成功：" + WiFi.localIP().toString());
    wifiFailCount = 0;
    wifiConnecting = false;
    stopNetworkServices();
    webServer.begin();     // 路由已在 setup 注册一次，stop/begin 不丢失
    mcpBegin();
}

/**
 * 功能：按配置尝试连接 STA WiFi，并在需要时进入 AP 配网模式。
 * 参数：无
 * 返回：WiFi 连接成功返回 true，转入 AP 模式返回 false。
 * 说明：wifiRetry 为 0 时持续重试且不自动进 AP，但长按 IO0 仍可强制配网。
 */
bool connectWifiWithRetry()
{
    if(cfg_wifi_ssid.length() == 0 || cfg_mcp_token.length() == 0) {
        startAP();
        return false;
    }
    uint8_t attempt = 0;
    while(true) {
        // 长按 IO0 急救：即使 wifiRetry=0 也允许强制进 AP 配网，避免彻底卡死
        if(digitalRead(KEY_CLR) == LOW) {
            unsigned long hold = millis();
            while(digitalRead(KEY_CLR) == LOW && millis() - hold < keyHoldTime) delay(50);
            if(digitalRead(KEY_CLR) == LOW) {
                Serial.println("长按IO0，强制进入配网");
                startAP();
                return false;
            }
        }
        attempt++;
        Serial.print("WiFi 连接尝试 "); Serial.print(attempt);
        if(cfg_wifi_retry > 0) { Serial.print("/"); Serial.print(cfg_wifi_retry); }
        Serial.println();
        stopNetworkServices();
        WiFi.disconnect();      // 先清掉上一次未完成的连接，避免状态残留导致一直判为连接中
        WiFi.mode(WIFI_STA);
        isAPMode = false;
        WiFi.begin(cfg_wifi_ssid.c_str(), cfg_wifi_pwd.c_str());
        uint32_t t = millis();
        while(millis() - t < wifiConnectTimeout) {
            if(WiFi.status() == WL_CONNECTED) {
                onWifiConnected();
                return true;
            }
            delay(300);
        }
        Serial.print("本次连接超时，WiFi状态码="); Serial.println((int)WiFi.status());
        if(cfg_wifi_retry == 0) {
            // 0 = 只连 WiFi，永不进 AP：持续重试
            delay(500);
            continue;
        }
        if(attempt >= cfg_wifi_retry) {
            Serial.println("达到最大重试次数，切 AP 兜底");
            startAP();
            return false;
        }
        delay(500);
    }
}

/**
 * 功能：在 STA 模式下处理 WiFi 断开、重连计时与失败计数。
 * 参数：无
 * 返回：无
 * 说明：重试次数大于 0 且耗尽时切入 AP；为 0 时持续重连。
 */
void handleWifiRuntime()
{
    if(isAPMode) return;
    if(WiFi.status() == WL_CONNECTED) {
        wifiFailCount = 0;
        wifiConnecting = false;
        return;
    }
    if(!wifiConnecting) {
        if(millis() - wifiReconnTimer > wifiReconnInterval) {
            wifiConnecting = true;
            wifiConnectStart = millis();
            wifiFailCount++;
            Serial.print("WiFi 断开，重连尝试 "); Serial.print(wifiFailCount);
            if(cfg_wifi_retry > 0) { Serial.print("/"); Serial.print(cfg_wifi_retry); }
            Serial.println();
            WiFi.disconnect();  // reconnect() 对密码错误/搜不到AP不可靠，改为完整重连
            WiFi.begin(cfg_wifi_ssid.c_str(), cfg_wifi_pwd.c_str());
        }
        return;
    }
    // 连接中
    if(WiFi.status() == WL_CONNECTED) {
        onWifiConnected();
        return;
    }
    if(millis() - wifiConnectStart > wifiConnectTimeout) {
        Serial.print("重连超时，WiFi状态码="); Serial.println((int)WiFi.status());
        wifiConnecting = false;
        wifiReconnTimer = millis();
        if(cfg_wifi_retry > 0 && wifiFailCount >= cfg_wifi_retry) {
            Serial.println("运行期重连耗尽，切 AP 兜底");
            startAP();
        }
    }
}

/**
 * 功能：在 WiFi 在线且 MCP 离线时，按设定间隔重新启动 MCP 连接。
 * 参数：无
 * 返回：无
 * 说明：作为 MCP 客户端不自动重连时的兜底，AP 模式下不执行。
 */
void ensureMcpConnected()
{
    if(isAPMode) return;
    if(WiFi.status() != WL_CONNECTED) return;
    if(mcpOnline) return;
    if(millis() - mcpLastBegin < mcpRebeginInterval) return;
    Serial.println("MCP 离线，重新连接");
    mcpBegin();
}

/**
 * 功能：检查异步 WiFi 扫描进度，并在完成后缓存扫描结果。
 * 参数：无
 * 返回：无
 * 说明：扫描进行中直接返回，不阻塞 loop；结果最多保留 MAX_SCAN 条。
 */
void processScan()
{
    if(!scanRunning) return;
    int8_t done = WiFi.scanComplete();
    if(done == WIFI_SCAN_RUNNING) return;   // 仍在扫描，直接返回，不阻塞 loop
    if(done > 0) {
        scanCount = (uint8_t)(done > MAX_SCAN ? MAX_SCAN : done);
        for(uint8_t i=0;i<scanCount;i++){
            scanSsids[i] = WiFi.SSID(i);
            scanRssis[i] = WiFi.RSSI(i);
            scanEncs[i]  = WiFi.encryptionType(i);
        }
        scanReady = true;
        Serial.print("扫描完成，共 "); Serial.print(scanCount); Serial.println(" 个");
    } else {
        scanCount = 0; scanReady = true;
        Serial.println("扫描完成，无结果");
    }
    scanRunning = false;
    WiFi.scanDelete();
}

/**
 * 功能：启动 AP 配网热点、 captive portal DNS 及 Web 服务。
 * 参数：无
 * 返回：无
 * 说明：使用 AP+STA 模式支持异步扫描，并重置重连与扫描状态。
 */
void startAP()
{
    if(isAPMode) return;        // 已在配网模式：不再重复关/开热点，避免热点闪断导致页面掉线
    Serial.println("===== 进入配网模式 =====");
    stopNetworkServices();
    flashLedQuick();
    WiFi.disconnect();          // 停掉 STA 侧未完成的连接，再开热点
    WiFi.mode(WIFI_AP_STA);     // AP + STA：开热点的同时 STA 可扫描 WiFi
    apSSID = "XiaoZhi-16Relay-" + getMacSuffix();
    bool apOk = WiFi.softAP(apSSID.c_str());
    if(!apOk) {                 // 偶发启动失败时重试一次，避免热点没起来却无任何提示
        Serial.println("softAP 启动失败，500ms 后重试");
        delay(500);
        apOk = WiFi.softAP(apSSID.c_str());
    }
    Serial.print("softAP 启动"); Serial.println(apOk ? "成功" : "失败");
    isAPMode = true;
    mcpOnline = false;           // 清除 STA 阶段残留的 MCP 在线状态
    mcpToolsRegistered = false;  // 下次上线后重新注册工具
    wifiConnecting = false;
    wifiFailCount = 0;
    scanRunning = false; scanReady = false; scanCount = 0;
    Serial.print("AP SSID："); Serial.println(apSSID);
    Serial.print("AP IP："); Serial.println(WiFi.softAPIP().toString());
    dnsServer.start(53, "*", WiFi.softAPIP());
    webServer.begin();     // 路由已在 setup 注册一次
}

/**
 * 功能：恢复出厂设置，清空 WiFi、MCP、板号与通道名称并重启。
 * 参数：无
 * 返回：无（函数内部直接重启，不会返回）
 * 说明：板子序号回到 01，重试次数回到默认 0 次，通道名回到第一路~第十六路；
 *       重启后 WiFi 与 Token 为空，会自动进入 AP 配网模式。
 */
void factoryReset()
{
    Serial.println("长按IO0 10秒，恢复出厂设置");
    cfg_wifi_ssid  = "";
    cfg_wifi_pwd   = "";
    cfg_mcp_token  = "";
    boardSuffix    = "01";
    cfg_wifi_retry = 0;
    saveConfig();
    for(int i=0;i<16;i++) chName[i] = defaultChName[i];
    saveNames();
    flashLedQuick();           // 快闪提示已清除
    bootSrcFlag = BOOTSRC_MAGIC | BOOTSRC_FACTORY;
    delay(300);
    LittleFS.end();
    ESP.restart();
}

/* ========================= setup / loop ========================= */

/**
 * 功能：初始化串口、存储、通道引脚和 Web 路由，并建立初始网络连接。
 * 参数：无
 * 返回：无
 * 说明：Web 路由仅在此注册一次；缺少必要配置时直接进入 AP 模式。
 */
void setup()
{
    Serial.begin(115200);
    // 读取并清除上次软件重启的来源标记（RTC 内存在软件复位后仍保留）
    uint32_t bf = bootSrcFlag;
    bootSrcFlag = 0;
    if((bf & 0xFFFF0000u) == BOOTSRC_MAGIC) {
        if((bf & 0xFFu) == BOOTSRC_FACTORY)     bootSrcText = "，恢复出厂后重启";
        else if((bf & 0xFFu) == BOOTSRC_SAVE)   bootSrcText = "，保存配置后重启";
    }
    Serial.println("----------------------------------------");
    Serial.println("16路继电器 MCP外设 " FIRMWARE_VERSION "｜LittleFS + WiFi重试兜底 + 同步扫描 + SandColor UI");
    Serial.println("----------------------------------------");
    pinMode(KEY_CLR, INPUT_PULLUP);

    if(!LittleFS.begin(true)) {
        Serial.println("LittleFS 挂载失败，已尝试格式化");
    } else {
        Serial.println("LittleFS 挂载成功");
    }
    loadConfig();
    loadNames();

    for(int i=0;i<16;i++)
    {
        pinMode(chPin[i], OUTPUT);
        digitalWrite(chPin[i], CH_OFF);
    }
    pinMode(LED, OUTPUT);
    digitalWrite(LED, LED_OFF);

    registerWebRoutes();   // 路由只注册一次，stop/begin 不丢失，避免切换时 handler 累积

    WiFi.persistent(false);        // 不把每次连接参数写进 flash
    WiFi.setAutoReconnect(false);  // 重连全由自己的状态机控制，避免驱动层自动重连干扰

    if(cfg_wifi_ssid.length() > 0 && cfg_mcp_token.length() > 0)
    {
        connectWifiWithRetry();   // 失败时函数内部已切 AP，无需外层再调
    } else {
        startAP();
    }
}

/**
 * 功能：循环处理模式切换、按键配网、网络服务、异步扫描及 LED 状态。
 * 参数：无
 * 返回：无
 * 说明：AP 模式处理 DNS 和扫描，STA 模式维护 WiFi 与 MCP 连接。
 */
void loop()
{
    // 语音指令延时切 AP
    if(triggerAP)
    {
        if(millis() - apDelayTimer > apDelayMs)
        {
            triggerAP = false;
            apDelayTimer = 0;
            Serial.println("延时到，切换AP配网");
            startAP();
        }
    }

    // 退出配网页：延时切回 STA（不在 handleClient 栈内切换）
    if(triggerSTA)
    {
        if(millis() - staDelayTimer > 300)
        {
            triggerSTA = false;
            Serial.println("退出配网，切回 STA");
            connectWifiWithRetry();
        }
    }

    // 长按 IO0 两秒进配网，长按十秒恢复出厂设置
    // keyArmed：开机后必须先见到一次松开（HIGH）才允许计时，防止 GPIO0 被外部电路持续拉低导致误恢复出厂
    static bool keyArmed = false;
    if(digitalRead(KEY_CLR) == HIGH)
    {
        keyArmed = true;
        keyPressStart = 0;
        clearingFlag = false;
        factoryFlag = false;
    }
    else if(keyArmed)
    {
        if(keyPressStart == 0) keyPressStart = millis();
        unsigned long heldMs = millis() - keyPressStart;
        if(heldMs >= factoryHoldTime && !factoryFlag)
        {
            factoryFlag = true;
            factoryReset();            // 内部直接重启，不会返回
        }
        if(heldMs >= keyHoldTime && !clearingFlag)
        {
            clearingFlag = true;
            Serial.println("长按IO0，进入配网");
            startAP();
        }
    }

    if(isAPMode)
    {
        processScan();               // 非阻塞回收扫描结果
        dnsServer.processNextRequest();
        webServer.handleClient();
    } else {
        handleWifiRuntime();         // 断网重连状态机
        ensureMcpConnected();        // MCP 离线兜底重连
        mcpClient.loop();
        webServer.handleClient();
    }

    // LED：STA 模式下 MCP 在线常亮；AP 配网模式或 MCP 离线时慢闪
    if(!isAPMode && mcpOnline)
    {
        digitalWrite(LED, LED_ON);
    } else {
        if(millis() - ledTimer > blinkInterval)
        {
            ledTimer = millis();
            static bool ledState = false;
            ledState = !ledState;
            digitalWrite(LED, ledState);
        }
    }
}
