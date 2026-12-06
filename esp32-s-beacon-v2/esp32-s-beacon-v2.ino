/*
  ESP32-S / NodeMCU-32S Atomic Beacon V2 — chimungwu's JJY project, Arduino C++.
  Arduino-ESP32 3.x; WiFiManager (tzapu).
  Classic ESP32: GPIO26 -> 560 ohm -> small loop coil -> GND.
  ESP32-S2/S3: GPIO7 -> 560 ohm -> small loop coil -> GND.
  Classic ESP32: optional GPIO2 onboard LED, active HIGH by default.
  S2/S3: LED disabled by default; verify your board before enabling.
  JJY defaults to JST (UTC+9), with optional UTC+8 payload; BPC and UI stay UTC+8.
  Sources: https://www.nict.go.jp/en/sts/jjy_signal.html
           https://en.wikipedia.org/wiki/BPC_(time_signal)
  JJY defaults to OOK; optional weak carrier uses a PWM fundamental approximation.
  Experimental BPC still uses OOK.
  RF is OFF at boot; daily scheduling is opt-in. Do not expose UI to internet.
  Prototype: compile, scope and receiver testing required before deployment.
*/
#include <Arduino.h>
#include <WiFi.h>
#include <WiFiManager.h>
#include <WebServer.h>
#include <Preferences.h>
#include <esp_sntp.h>
#include <esp_wifi.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <sys/time.h>
#include <atomic>

// Select pins at compile time. Never use classic ESP32 GPIO6-11 (flash).
#if defined(CONFIG_IDF_TARGET_ESP32)
constexpr int RF_PIN=26;
constexpr int LED_PIN=2; // Set to -1 if not present; do not add loads affecting boot straps.
constexpr int LED_ON=HIGH, LED_OFF=LOW;
#elif defined(CONFIG_IDF_TARGET_ESP32S3) || defined(CONFIG_IDF_TARGET_ESP32S2)
constexpr int RF_PIN=7; // For plain DevKit; verify camera/peripheral pin conflicts.
constexpr int LED_PIN=-1;
constexpr int LED_ON=HIGH, LED_OFF=LOW;
#else
#error "Select ESP32 Dev Module, NodeMCU-32S, ESP32S2 or ESP32S3 Dev Module. C3 has its own sketch."
#endif
void statusLED(bool on){
  if(LED_PIN>=0) digitalWrite(LED_PIN,on?LED_ON:LED_OFF);
}
constexpr char VERSION[]="2.0.8";
constexpr int MODES[]={40000,60000,68500};
constexpr const char *MODE_LABELS[]={"JJY 40 kHz","JJY 60 kHz","BPC 68.5 kHz（實驗）"};
constexpr uint32_t MAX_AGE=24UL*60*60*1000;
// For a 0/3.3 V rectangular wave, fundamental magnitude scales as sin(pi*duty).
// At 8-bit resolution, 8/256 vs 128/256 gives sin(pi/32) / sin(pi/2) ~= 9.8%.
// The GPIO peak voltage does not change. Coil field, harmonics and timing must be measured.
constexpr uint8_t HIGH_DUTY=128, JJY_WEAK_DUTY=8;
WebServer web(80);
Preferences prefs;
String pass, formToken, deviceName, bootName, portalPass;
constexpr const char *SETUP_WIFI="JJY-Beacon-Setup";
constexpr const char *DEFAULT_HOST="atomic-beacon";
constexpr const char *NTP_LABELS[]={"自動備援","台灣國家標準時間","Cloudflare","Google Public NTP","NTP Pool"};
constexpr const char *NTP_HOSTS[]={"","clock.stdtime.gov.tw","time.cloudflare.com","time.google.com","pool.ntp.org"};
constexpr int NTP_COUNT=sizeof(NTP_HOSTS)/sizeof(*NTP_HOSTS);
int ntpSource=0;
std::atomic<bool> configBusy{false};
std::atomic<uint32_t> syncedAt{0};
enum class SyncResult { Idle, Pending, Success, Timeout, Offline };
SyncResult manualSync=SyncResult::Idle;
uint32_t manualSince=0, manualGen=0, portalRequestedAt=0;
bool portalRequested=false;
struct BeaconSettings { int mode, minutes, schedule, jjyOffset; bool weakCarrier; };
constexpr uint32_t packSettings(BeaconSettings s);
constexpr BeaconSettings unpackSettings(uint32_t v);
bool validSettings(BeaconSettings s);
BeaconSettings currentSettings();
constexpr uint32_t packSettings(BeaconSettings s){ 
  return uint32_t(s.mode)|(uint32_t(s.minutes)<<2)|(uint32_t(s.schedule+1)<<6)|(uint32_t(s.jjyOffset-8)<<17)|(uint32_t(s.weakCarrier)<<18);
}
constexpr BeaconSettings unpackSettings(uint32_t v){
  return {int(v&3),int((v>>2)&15),int((v>>6)&2047)-1,8+int((v>>17)&1),bool((v>>18)&1)};
}
bool validSettings(BeaconSettings s){
  return s.mode>=0&&s.mode<=2 && s.minutes>=3&&s.minutes<=15 && s.schedule>=-1&&s.schedule<=1439 && (s.jjyOffset==8||s.jjyOffset==9);
}
std::atomic<uint32_t> savedConfig{packSettings({0,5,-1,9,false})};
BeaconSettings currentSettings(){return unpackSettings(savedConfig.load());}
std::atomic<int> command{0}, state{0}, reason{0};
std::atomic<uint32_t> lastSync{0}, generation{0};
std::atomic<bool> synced{false}, rfReady{false}, wifiOnline{false}, bootPending{false};
std::atomic<int> remaining{0}, activeMode{-1}, activeOffset{0};
std::atomic<uint32_t> pwmHz{0};
std::atomic<bool> activeWeakCarrier{false};

bool fresh(){
  return synced.load() && (uint32_t)(millis()-lastSync.load()) < MAX_AGE;
}
void timeUpdated(struct timeval *tv){
  if(tv && tv->tv_sec >= 1704067200){
    syncedAt.store(uint32_t(tv->tv_sec)); lastSync.store(millis()); synced.store(true); generation.fetch_add(1);
  }
}
int transmitOffset(int selected,int jjyHours){
  return (selected==2||jjyHours==8)?8:9;
}
tm zoneTime(time_t epoch,int hours){
  epoch += hours*3600L; tm result{}; gmtime_r(&epoch,&result); return result;
}
int bcd(int v){return ((v/10)<<4)|(v%10);}
void bits(int8_t *f,const int *positions,int n,int value){
  for(int i=0;i<n;i++) f[positions[i]]=(value>>(n-i-1))&1;
}
void jjyFrame(const tm &t,int8_t *f){
  for(int i=0;i<60;i++) f[i]=0;
  const int markers[]={0,9,19,29,39,49,59};
  for(int p:markers) f[p]=-1;
  const int mp[]={1,2,3,5,6,7,8}, hp[]={12,13,15,16,17,18};
  const int dp[]={22,23,25,26,27,28,30,31,32,33};
  const int yp[]={41,42,43,44,45,46,47,48}, wp[]={50,51,52};
  int day=t.tm_yday+1;
  int dayBcd=((day/100)<<8)|bcd(day%100);
  bits(f,mp,7,bcd(t.tm_min)); bits(f,hp,6,bcd(t.tm_hour));
  bits(f,dp,10,dayBcd); bits(f,yp,8,bcd((t.tm_year+1900)%100));
  bits(f,wp,3,t.tm_wday);
  for(int p:hp) f[36]^=f[p];
  for(int p:mp) f[37]^=f[p];
  // Normal minute only; no leap-second announcement/handling or station ID.
}
int parity(int8_t *f,int first,int last){
  int p=0; for(int i=first;i<=last;i++) p^=(f[i]>>1)^(f[i]&1);
  return p&1;
}
void bpcFrame(const tm &t,int8_t *f){
  for(int i=0;i<20;i++) f[i]=0;
  f[0]=-1; f[1]=t.tm_sec/20;
  int h=t.tm_hour%12, m=t.tm_min, d=t.tm_mday, mon=t.tm_mon+1;
  int y=(t.tm_year+1900)%100, w=t.tm_wday?t.tm_wday:7;
  f[3]=(h>>2)&3; f[4]=h&3;
  f[5]=(m>>4)&3; f[6]=(m>>2)&3; f[7]=m&3;
  f[8]=(w>>2)&1; f[9]=w&3;
  f[10]=((t.tm_hour>=12)?2:0)|parity(f,1,9);
  f[11]=(d>>4)&1; f[12]=(d>>2)&3; f[13]=d&3;
  f[14]=(mon>>2)&3; f[15]=mon&3;
  f[16]=(y>>4)&3; f[17]=(y>>2)&3; f[18]=y&3;
  f[19]=((y&64)?2:0)|parity(f,11,18);
}
void carrierDuty(uint8_t duty){
  ledcWrite(RF_PIN,duty);
  statusLED(duty==HIGH_DUTY);
}
void carrier(bool on){
  carrierDuty(on?HIGH_DUTY:0);
}

constexpr int64_t SEC_US=1000000, MIN_US=60*SEC_US;
constexpr int64_t EDGE_LATE_US=4000, CLOCK_STEP_US=100000;
constexpr uint32_t START_MAX_AGE_MS=5UL*60*1000, SYNC_WAIT_MS=25000;
std::atomic<bool> requestNtp{false};

struct ClockSample { int64_t mono, utc; };
ClockSample sampleClock();
ClockSample sampleClock(){
  int64_t start=esp_timer_get_time();
  timeval tv{}; gettimeofday(&tv,nullptr);
  return {start+(esp_timer_get_time()-start)/2,(int64_t)tv.tv_sec*SEC_US+tv.tv_usec};
}
bool freshForStart(){
  return synced.load() && (uint32_t)(millis()-lastSync.load())<START_MAX_AGE_MS;
}
struct RfPlan { int64_t edge, minute, end, second; };
RfPlan planRf(ClockSample c,int durationMin,bool leadingMarker);
RfPlan planRf(ClockSample c,int durationMin,bool leadingMarker){
  int64_t minute=(c.utc/MIN_US+1)*MIN_US;
  int64_t lead=leadingMarker?SEC_US:0;
  if(minute-lead-c.utc<100000) minute+=MIN_US;
  int64_t start=c.mono+(minute-lead-c.utc);
  return {start,start+lead,start+lead+durationMin*MIN_US,minute/SEC_US-(leadingMarker?1:0)};
}
int64_t pulseWidth(int selected,int8_t symbol){
  if(selected==2) return symbol<0?0:(symbol+1)*100000LL;
  return symbol<0?200000:(symbol?500000:800000);
}
void configureNtp(){
  if(ntpSource==0) configTime(0,0,NTP_HOSTS[1],NTP_HOSTS[2],NTP_HOSTS[4]);
  else configTime(0,0,NTP_HOSTS[ntpSource],nullptr,nullptr);
}
void rfWake(void *task){xTaskNotifyGive(static_cast<TaskHandle_t>(task));}

void rfTask(void *unused){
  const auto self=xTaskGetCurrentTaskHandle();
  esp_timer_handle_t timer=nullptr;
  esp_timer_create_args_t args{};
  args.callback=rfWake; args.arg=self; args.dispatch_method=ESP_TIMER_TASK; args.name="beacon-edge";
  if(esp_timer_create(&args,&timer)!=ESP_OK){bootPending.store(false);rfReady.store(false);reason.store(3);carrier(false);vTaskDelete(nullptr);return;}

  ClockSample anchor{};
  RfPlan plan{};
  int64_t edge=0, second=0, frameEpoch=-1;
  uint32_t gen=0, syncStarted=0;
  int selected=0, txZone=9, duration=0, retryCount=0, lastScheduleDay=-1;
  bool secondEdge=false, weakCarrier=false;
  int8_t frame[60]{};
  auto stop=[&](int why){
    carrier(false); requestNtp.store(false); reason.store(why);
    remaining.store(0); activeMode.store(-1); activeOffset.store(0); pwmHz.store(0); activeWeakCarrier.store(false); state.store(0);
  };
  auto setPlan=[&](ClockSample c){
    carrier(false); anchor=c;
    plan=planRf(c,duration,selected!=2);
    edge=plan.edge; second=plan.second; secondEdge=false; frameEpoch=-1;
    state.store(1);
  };
  auto start=[&](BeaconSettings config){
    if(!rfReady.load()){stop(3);return;}
    selected=config.mode; duration=config.minutes; retryCount=0;
    carrier(false);
    if(selected<0||selected>2){stop(3);return;}
    uint32_t hz=ledcChangeFrequency(RF_PIN,MODES[selected],8);
    if(!hz){stop(3);return;}
    txZone=transmitOffset(selected,config.jjyOffset);
    weakCarrier=selected!=2 && config.weakCarrier;
    activeWeakCarrier.store(weakCarrier);
    activeMode.store(selected); activeOffset.store(txZone); pwmHz.store(hz);
    gen=generation.load();
    if(freshForStart()){reason.store(0);setPlan(sampleClock());return;}
    syncStarted=millis();remaining.store(0);reason.store(0);
    state.store(3);requestNtp.store(true);
  };
  auto retry=[&](int why,ClockSample c){
    if(++retryCount>2){stop(why);return;}
    reason.store(why==4?7:8);
    setPlan(c);
  };

  for(;;){
    int cmd=command.exchange(0);
    const BeaconSettings config=currentSettings();
    if(config.schedule>=0) bootPending.store(false);
    int dueDay=-1;
    if(config.schedule>=0 && fresh()){
      tm taiwan=zoneTime(time(nullptr),8);
      if(config.schedule==taiwan.tm_hour*60+taiwan.tm_min){
        dueDay=(taiwan.tm_year+1900)*1000+taiwan.tm_yday;
      }
    }
    // Manual actions take precedence over the once-per-boot session.
    if(cmd==2){
      bootPending.store(false);
      if(dueDay>=0) lastScheduleDay=dueDay;
      stop(1);
    }else if(cmd==1 && state.load()==0){
      bootPending.store(false);
      if(dueDay>=0) lastScheduleDay=dueDay;
      start(config);
    }else if(state.load()==0 && !configBusy.load()){
      if(bootPending.load() && wifiOnline.load() && freshForStart()){
        bootPending.store(false);
        if(dueDay>=0) lastScheduleDay=dueDay;
        start(config);
      }else if(wifiOnline.load() && dueDay>=0 && lastScheduleDay!=dueDay){
        lastScheduleDay=dueDay;
        start(config);
      }
    }

    int s=state.load();
    if(s==3){
      if(generation.load()!=gen && freshForStart()){
        gen=generation.load();reason.store(0);setPlan(sampleClock());
      }else if((uint32_t)(millis()-syncStarted)>=SYNC_WAIT_MS) stop(6);
    }
    if(s==1||s==2){
      uint32_t currentGen=generation.load();
      if(currentGen!=gen){
        ClockSample c=sampleClock();
        gen=currentGen;
        int64_t shift=c.utc-(anchor.utc+c.mono-anchor.mono);
        if(shift>CLOCK_STEP_US||shift<-CLOCK_STEP_US){
          retry(2,c);s=0;
        }
        // Small SNTP adjustments never change the active pulse deadlines.
      }
      if(s!=0){
        int64_t now=esp_timer_get_time();
        int64_t left=(s==1?plan.minute:plan.end)-now;
        remaining.store(left>0?(int)((left+SEC_US-1)/SEC_US):0);
        if(now>=plan.end) stop(5);
        else if(now>=edge){
          int8_t symbol=0;
          if(!secondEdge){
            int cycle=selected==2?20:60;
            int64_t base=second-second%cycle;
            if(base!=frameEpoch){
              tm t=zoneTime((time_t)base,txZone);
              if(selected==2) bpcFrame(t,frame); else jjyFrame(t,frame);
              frameEpoch=base;
            }
            symbol=frame[second%cycle];
          }
          now=esp_timer_get_time();
          if(now-edge>EDGE_LATE_US) retry(4,sampleClock());
          else if(secondEdge){
            // Preserve BPC polarity; only optional JJY weak mode keeps a residual carrier.
            carrierDuty(selected==2?HIGH_DUTY:(weakCarrier?JJY_WEAK_DUTY:0));
            int cycle=selected==2?20:60;
            edge+=SEC_US-pulseWidth(selected,frame[second%cycle]);
            ++second;secondEdge=false;
          }else{
            if(s==1 && edge>=plan.minute){reason.store(0);state.store(2);}
            carrier(selected!=2||symbol<0);
            int64_t width=pulseWidth(selected,symbol);
            if(width){edge+=width;secondEdge=true;}
            else {edge+=SEC_US;++second;}
          }
        }
      }
    }

    s=state.load();
    if(s==1||s==2){
      int64_t wait= edge-esp_timer_get_time();
      // Wake regularly for commands or reported clock steps, even while armed.
      if(wait>30000) wait=30000;
      if(wait>0){
        if(esp_timer_start_once(timer,wait)!=ESP_OK){stop(3);continue;}
        ulTaskNotifyTake(pdTRUE,pdMS_TO_TICKS(100)+1);
        esp_timer_stop(timer);
      }
    }else vTaskDelay(pdMS_TO_TICKS(10)+1);
  }
}

bool lanRequest(bool changing=false){
  if(WiFi.status()==WL_CONNECTED){
    IPAddress local=WiFi.localIP();
    const uint32_t mask=(uint32_t)WiFi.subnetMask();
    const String addr=local.toString();
    const String host=web.hostHeader();
    if(mask && ((uint32_t)web.client().remoteIP() & mask)==((uint32_t)local & mask)
       && (host==addr || host==addr+":80")
       && (!changing || web.arg("csrf")==formToken)) return true;
  }
  web.send(403,"text/plain","Use the ESP32 LAN IP directly; reload before submitting.");
  return false;
}
bool validNumber(const String &s,int lo,int hi,int &out){
  if(!s.length()||s.length()>5) return false;
  for(unsigned i=0;i<s.length();i++) if(s[i]<'0'||s[i]>'9') return false;
  out=s.toInt();return out>=lo&&out<=hi;
}
void redirectHome(){web.sendHeader("Location","/");web.send(303,"text/plain","");}
const char *stateName(){
  switch(state.load()){case 1:return "等待整分鐘";case 2:return "授時中";case 3:return "等待最新 NTP";default:
    if(bootPending.load()) return wifiOnline.load()?"開機後等待 NTP":"開機後等待 Wi-Fi";
    return "待機";
  }
}
const char *reasonName(){
  switch(reason.load()){
    case 1:return "手動停止"; case 2:return "NTP 不新鮮或校時更新";
    case 3:return "PWM 設定失敗";case 4:return "時間邊界異常";
    case 5:return "本次發射結束（不代表手錶收訊成功）";
    case 6:return "未收到最新 NTP，未發射";case 7:return "錯過脈衝邊界，等下一個整分鐘重試";
    case 8:return "NTP 時差過大，等下一個整分鐘重試";default:return "—";
  }
}
String jsonString(const String &value){
  String out="\"";
  for(unsigned i=0;i<value.length();i++){
    unsigned char c=value[i];
    if(c=='"'||c=='\\'){out+='\\';out+=char(c);}
    else if(c<0x20){char esc[7];snprintf(esc,sizeof(esc),"\\u%04x",unsigned(c));out+=esc;}
    else out+=char(c);
  }
  return out+"\"";
}
const char *syncStatus(){
  switch(manualSync){
    case SyncResult::Pending:return "pending";
    case SyncResult::Success:return "success";
    case SyncResult::Timeout:return "timeout";
    case SyncResult::Offline:return "offline";
    default:return "idle";
  }
}
bool validHost(const String &s){
  if(!s.length()||s.length()>32||s[0]=='-'||s[s.length()-1]=='-')return false;
  for(unsigned i=0;i<s.length();i++){
    char c=s[i];
    if(!((c>='a'&&c<='z')||(c>='0'&&c<='9')||c=='-'))return false;
  }
  return true;
}
bool idleForConfig(){return state.load()==0 && activeMode.load()<0 && command.load()==0 && !configBusy.load();}
void handleNtp(){
  if(!lanRequest(true))return;
  if(!idleForConfig()){web.send(409,"text/plain; charset=utf-8","請在待機時同步");return;}
  int selected;
  if(!validNumber(web.arg("ntpSource"),0,NTP_COUNT-1,selected)){
    web.send(400,"text/plain; charset=utf-8","NTP 來源無效");return;
  }
  if(selected!=ntpSource && prefs.putInt("ntp-source",selected)!=sizeof(int)){
    web.send(500,"text/plain; charset=utf-8","無法儲存來源");return;
  }
  ntpSource=selected;configBusy.store(true);
  manualSync=SyncResult::Pending;manualGen=generation.load();manualSince=millis();
  configureNtp();
  web.send(202,"text/plain","");
}
void handleDeviceName(){
  if(!lanRequest(true))return;
  String name=web.arg("deviceName");
  name.trim();name.toLowerCase();
  if(!validHost(name)){
    web.send(400,"text/plain; charset=utf-8","主機名稱只能用 1–32 個英數字和連字號，連字號不能放在首尾。");return;
  }
  if(name!=deviceName && prefs.putString("device-name",name)==0){
    web.send(500,"text/plain; charset=utf-8","無法儲存主機名稱");return;
  }
  deviceName=name;
  web.sendHeader("Location","/?device=1#device");
  web.send(303,"text/plain","");
}
void handleWifiPortal(){
  if(!lanRequest(true))return;
  if(!idleForConfig()||bootPending.load()){web.send(409,"text/plain; charset=utf-8","請在待機時切換網路");return;}
  char key[13];
  snprintf(key,sizeof(key),"AB-%08lx",(unsigned long)esp_random());
  portalPass=key;configBusy.store(true);portalRequested=true;portalRequestedAt=millis();
  web.sendHeader("Cache-Control","no-store");
  web.send(202,"application/json","{\"ssid\":"+jsonString(SETUP_WIFI)+",\"key\":"+jsonString(portalPass)+"}");
}
void runWifiPortal(){
  wifi_config_t old{};
  const bool haveOld=esp_wifi_get_config(WIFI_IF_STA,&old)==ESP_OK && old.sta.ssid[0]!=0;
  WiFi.setAutoReconnect(false);
  web.stop();
  WiFiManager wm;
  wm.setDebugOutput(false);wm.setConfigPortalTimeout(180);wm.setSaveConnectTimeout(20);
  wm.setBreakAfterConfig(true);
  const char* menu[]={"wifi","exit"};wm.setMenu(menu,2);
  const bool connected=wm.startConfigPortal(SETUP_WIFI,portalPass.c_str());
  portalPass="";
  WiFi.mode(WIFI_STA);
  if(!connected && haveOld){
    WiFi.disconnect(false,false);
    esp_wifi_set_storage(WIFI_STORAGE_FLASH);
    esp_wifi_set_config(WIFI_IF_STA,&old);
    WiFi.begin();
  }
  WiFi.setAutoReconnect(true);
  wifiOnline.store(false);configBusy.store(false);
  web.begin();
}
void sendStatus(){
  if(!lanRequest())return;
  tm t=zoneTime(time(nullptr),8);char stamp[32]="--";
  if(fresh())strftime(stamp,sizeof(stamp),"%Y-%m-%d %H:%M:%S",&t);
  String json="{\"time\":\""+String(stamp)+"\",\"state\":\""+stateName()+
    "\",\"ntp\":"+(fresh()?"true":"false")+
    ",\"remaining\":"+String(remaining.load())+",\"reason\":\""+reasonName()+"\"";
  const int running=activeMode.load();
  const BeaconSettings config=currentSettings();
  json+=",\"version\":\""+String(VERSION)+"\",\"mode\":\""+MODE_LABELS[config.mode]+"\"";
  json+=",\"activeMode\":";
  json+=(running>=0 && running<=2)?("\""+String(MODE_LABELS[running])+"\""):String("null");
  json+=",\"pwmHz\":"+String(pwmHz.load());
  json+=",\"jjyOffset\":"+String(config.jjyOffset)+",\"activeOffset\":"+String(activeOffset.load());
  json+=",\"modeId\":"+String(config.mode)+",\"minutes\":"+String(config.minutes)+",\"schedule\":"+String(config.schedule);
  json+=",\"weakCarrier\":"+String(config.weakCarrier?"true":"false")+
    ",\"activeWeakCarrier\":"+String(activeWeakCarrier.load()?"true":"false");
  const uint32_t last=syncedAt.load();
  char lastStamp[32]="";
  if(last){tm tw=zoneTime(last,8);strftime(lastStamp,sizeof(lastStamp),"%Y-%m-%d %H:%M:%S",&tw);}
  json+=",\"ntpSource\":"+String(ntpSource)+",\"ntpSync\":"+jsonString(syncStatus())+
        ",\"lastNtp\":"+jsonString(lastStamp)+",\"network\":"+jsonString(WiFi.SSID())+
        ",\"ip\":"+jsonString(WiFi.localIP().toString())+",\"host\":"+jsonString(bootName)+
        ",\"configBusy\":"+(configBusy.load()?"true":"false")+"}";
  web.sendHeader("Cache-Control","no-store");
  web.send(200,"application/json; charset=utf-8",json);
}
void home(){
  if(!lanRequest())return;
  const BeaconSettings config=currentSettings();
  String p=R"HTML(<!doctype html><html lang="zh-Hant"><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>阿銘的電波校時器 V2</title>
<style>
:root{color-scheme:light;--ink:#203a36;--muted:#53655c;--accent:#244f42;--line:#dcd3bc;--brass:#9c7643;--serif:"Songti TC","Noto Serif CJK TC","PMingLiU",Georgia,serif}
*{box-sizing:border-box}
body{font:16px/1.55 system-ui,sans-serif;color:var(--ink);margin:0;padding:clamp(12px,4vw,28px);background:radial-gradient(ellipse at 50% 0,#fbf7ec,#e9e3d3 90%);background-attachment:fixed;min-height:100vh}
main{max-width:650px;margin:auto}
header{display:flex;align-items:center;justify-content:space-between;gap:8px;flex-wrap:wrap;margin:4px 0 14px;padding:0 0 12px;border-bottom:1px solid #aa895866}.brand{display:flex;align-items:center;gap:12px}.emblem{width:38px;height:38px;padding:6px;border:1px solid #9c7643;border-radius:50%;color:#755529;flex:none}
h1{font:700 clamp(20px,5vw,30px)/1.16 var(--serif);margin:1px 0 0;letter-spacing:.055em}.brand small,.panel-index,.hours-unit{font:650 .68rem/1.3 ui-monospace,monospace;letter-spacing:.13em;color:#77582b}
small{color:var(--muted)}.version{padding:3px 8px;background:#faf6e9;border:1px solid #c7b592;border-radius:4px;color:#695432;white-space:nowrap;font:600 .7rem/1.4 ui-monospace,monospace}
section{background:#fffdf6;border:1px solid var(--line);border-radius:13px;padding:clamp(14px,4.5vw,25px);margin:12px 0;box-shadow:0 7px 20px #57442512}
h2{font:700 19px/1.3 var(--serif);margin:0}.panel-head{display:flex;align-items:baseline;gap:8px;border-bottom:1px solid #dcd3bc;padding-bottom:9px}
.hero{border:1px solid #b09566;background:linear-gradient(155deg,#fffdf4,#f3ecdc);box-shadow:inset 0 0 0 3px #fff9e9,0 9px 20px #57442516;color:var(--ink);--flip-top:#fffef8;--flip-bottom:#f2ebda}.clock-meta{display:flex;align-items:center;justify-content:space-between;gap:6px}.clock-meta .clock-label{border-left:2px solid var(--brass);padding-left:8px}
.clock-label{display:block;color:#436258;letter-spacing:.08em;font-size:.8rem}
#clock{display:grid;grid-template-columns:minmax(0,1fr) auto minmax(0,1fr) auto minmax(0,1fr);align-items:center;gap:clamp(3px,1.4vw,9px);margin:10px 0 5px;font:800 clamp(32px,12vw,88px)/1 system-ui,sans-serif;font-variant-numeric:tabular-nums;color:#234b41}
.colon{font-size:.65em;color:#906d3e;padding-bottom:.14em}
.flip{position:relative;isolation:isolate;aspect-ratio:1.49;border-radius:.10em;background:linear-gradient(var(--flip-top) 50%,var(--flip-bottom) 50%);box-shadow:inset 0 0 0 1px #7959234a,0 4px 7px #6a54311e}
.flip::after{position:absolute;content:"";width:100%;top:50%;border-top:1px solid #7c623959;pointer-events:none;z-index:4}
.face,.leaf{position:absolute;inset:0;display:grid;place-items:center;border-radius:inherit}
.leaf{visibility:hidden;pointer-events:none;backface-visibility:hidden;transform-origin:center}
.flip.changing .out{visibility:visible;background:var(--flip-top);clip-path:inset(0 0 50% 0);animation:flip-out .17s ease-in both}
.flip.changing .in{visibility:visible;background:var(--flip-bottom);clip-path:inset(50% 0 0 0);animation:flip-in .19s .17s ease-out both}
@keyframes flip-out{0%{transform:perspective(280px) rotateX(0deg)}100%{transform:perspective(280px) rotateX(-90deg);visibility:hidden}}
@keyframes flip-in{0%{transform:perspective(280px) rotateX(90deg)}100%{transform:perspective(280px) rotateX(0deg);visibility:hidden}}
@media(prefers-reduced-motion:reduce){.flip.changing .leaf{visibility:hidden;animation:none}}
#clock-date{display:block;min-height:1.6em;color:#52645a;font-variant-numeric:tabular-nums}
.status-panel{margin-top:14px;padding-top:13px;border-top:1px solid #c2ad81}
#state{display:inline-block;color:#24474b;background:#e4ece3;border-radius:4px;padding:3px 11px;font-size:.9rem;font-weight:700}
.hero[data-state="running"] #state{background:#e0eadf;color:#25483a}.hero[data-state="running"] #state::before{content:"";display:inline-block;width:7px;height:7px;margin-right:7px;border-radius:50%;background:#35744f;box-shadow:0 0 0 2px #35744f25;vertical-align:1px}
.hero p{margin:7px 0;color:#425950;overflow-wrap:anywhere}
.hero #active-freq{color:#263f37;font-variant-numeric:tabular-nums}#detail{font-size:.85rem}
label{display:block;margin:14px 0 5px;font-weight:650;font-size:.92rem}
select,input,button{font:inherit;min-height:44px;padding:9px 12px;border:1px solid #beb298;border-radius:7px}
select,input{width:100%;background:#f9f6ed;color:var(--ink);min-width:0}
button{background:var(--accent);color:white;cursor:pointer;font-weight:650}
button#save{background:#efe9da;color:#335449}
button.stop{margin-top:4px;background:#fff9f0;border-color:#c2a18b;color:#823e39}
button:disabled{opacity:.56;cursor:default}
:focus-visible{outline:3px solid #edaa42;outline-offset:2px}
.setting-group{padding:13px 0 15px;border-bottom:1px solid #e3dac6}
.setting-name{display:flex;gap:8px;align-items:baseline;margin:0;color:var(--ink);font:700 16px/1.35 var(--serif)}
.step-no{font:600 .68rem/1.3 ui-monospace,monospace;letter-spacing:.08em;color:#77582b}
.settings-grid{display:grid;grid-template-columns:minmax(0,1fr);gap:8px 14px}
.settings-grid label{margin-top:8px}.fine-print{display:block;margin-top:8px;line-height:1.4}
@media(min-width:540px){.settings-grid{grid-template-columns:repeat(2,minmax(0,1fr))}.signal-extra label{margin-top:10px}}
.actions{display:flex;flex-wrap:wrap;gap:8px;margin:12px 0 4px}.actions button{flex:1 1 150px}
#action-note{display:block;min-height:2.6em;margin-top:8px;line-height:1.4}
[hidden]{display:none!important}
.ntp-tools{margin-top:12px;padding-top:12px;border-top:1px solid #c2ad8170}
.ntp-tools .settings-grid{align-items:end}.ntp-tools button{width:100%}
#ntp-note{margin-top:7px;min-height:1.4em}.network-readout{overflow-wrap:anywhere;margin:8px 0}
#portal-help{white-space:pre-line;background:#edf3e9;border:1px solid #a9bca8;padding:9px;color:var(--ink);border-radius:7px;overflow-wrap:anywhere}
[role=status]{background:#e0f3e8;color:#194d3b;border-radius:10px;padding:8px 12px}
</style>
<main><header><div class="brand">
<svg class="emblem" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.4" stroke-linecap="round" aria-hidden="true"><circle cx="12" cy="12" r="2" fill="currentColor"/><path d="M7.8 7.8a6 6 0 0 0 0 8.4m8.4 0a6 6 0 0 0 0-8.4M4.9 4.9a10 10 0 0 0 0 14.2m14.2 0a10 10 0 0 0 0-14.2"/></svg>
<div><small>ATOMIC BEACON</small><h1>電波校時器</h1></div></div><small class="version">韌體 v__BEACON_VERSION__</small></header>
<section class="hero" id="dashboard" aria-label="台灣時間與授時狀態">
<div class="clock-meta"><span class="clock-label">台灣時間 UTC+8</span><span class="hours-unit" aria-hidden="true">24H · LOCAL</span></div>
<div id="clock" role="img" aria-label="等待時間同步">
<span class="flip" aria-hidden="true"><span class="face">--</span><span class="leaf out"></span><span class="leaf in"></span></span><span class="colon" aria-hidden="true">:</span>
<span class="flip" aria-hidden="true"><span class="face">--</span><span class="leaf out"></span><span class="leaf in"></span></span><span class="colon" aria-hidden="true">:</span>
<span class="flip" aria-hidden="true"><span class="face">--</span><span class="leaf out"></span><span class="leaf in"></span></span>
</div>
<small id="clock-date">等待時間同步</small>
<div class="status-panel">
<div id="state">讀取中</div><p><strong id="active-freq">讀取發射狀態…</strong></p><p id="active-zone">—</p><p id="detail">—</p>
<form method="post" action="/stop"><input type="hidden" name="csrf" value="__BEACON_FORM_TOKEN__"><button class="stop" type="submit">停止發射</button></form>
<form method="post" action="/ntp" class="ntp-tools" id="ntp-form">
<input type="hidden" name="csrf" value="__BEACON_FORM_TOKEN__">
<div class="settings-grid"><div><label for="ntp-source">NTP 校時來源</label><select id="ntp-source" name="ntpSource">)HTML";
  for(int i=0;i<NTP_COUNT;i++) p+="<option value='"+String(i)+"'"+(ntpSource==i?" selected":"")+">"+NTP_LABELS[i]+"</option>";
  p+=R"HTML(</select></div><button id="sync-ntp" type="submit" disabled>立即同步 NTP</button></div>
<small id="ntp-note" class="fine-print" role="status">儲存來源並校準裝置時間，不會手動發射。</small></form>
</div></section>
<section><div class="panel-head"><h2>授時設定</h2><span class="panel-index" aria-hidden="true">CONFIG</span></div>__SAVE_RESULT__
<form method="post" action="/settings"><input type="hidden" name="csrf" value="__BEACON_FORM_TOKEN__">
<div class="setting-group"><h3 class="setting-name"><span class="step-no" aria-hidden="true">01</span>發射訊號</h3>
<div class="settings-grid"><div><label for="mode">頻率</label><select id="mode" name="mode" required>)HTML";
  for(int i=0;i<3;i++)p+="<option value='"+String(i)+"'"+(config.mode==i?" selected":"")+">"+MODE_LABELS[i]+"</option>";
  p+="</select></div><div><label for='minutes'>發射長度（分鐘）</label><input id='minutes' name='minutes' type='number' min='3' max='15' required value='"+String(config.minutes)+"'></div></div>";
  p+="<div id='jjy-zone-row' class='settings-grid signal-extra'><div><label for='jjy-zone'>JJY 送出的時間</label><select id='jjy-zone' name='jjyOffset'>";
  p+="<option value='9'"+String(config.jjyOffset==9?" selected":"")+">日本標準時間（UTC+9）</option>";
  p+="<option value='8'"+String(config.jjyOffset==8?" selected":"")+">台灣時間（UTC+8）</option>";
  p+="</select></div><div><label for='jjy-wave'>JJY 波形</label><select id='jjy-wave' name='weakCarrier'>";
  p+="<option value='0'"+String(!config.weakCarrier?" selected":"")+">相容｜弱段關載波</option>";
  p+="<option value='1'"+String(config.weakCarrier?" selected":"")+">比較｜弱段保留載波</option>";
  p+="</select></div></div><small class='fine-print' id='bpc-note' hidden>BPC 固定使用台灣時間，為實驗模式。</small></div>";
  int sc=config.schedule;char hhmm[6]="03:00";
  if(sc>=0)snprintf(hhmm,sizeof(hhmm),"%02d:%02d",sc/60,sc%60);
  p+="<div class='setting-group'><h3 class='setting-name'><span class='step-no' aria-hidden='true'>02</span>自動授時</h3><div class='settings-grid'><div><label for='run-mode'>啟動方式</label><select id='run-mode' name='runMode' required>";
  p+="<option value='immediate'"+String(sc<0?" selected":"")+">立刻（插電連網後）</option>";
  p+="<option value='scheduled'"+String(sc>=0?" selected":"")+">定時（每天固定時間）</option></select></div>";
  p+="<div id='schedule-row'><label for='when'>每日授時時間（台灣時間）</label>";
  p+="<input id='when' type='time' name='when' value='"+String(hhmm)+"'></div></div><small class='fine-print' id='run-help'></small></div>";
  p+=R"HTML(<small id="action-note">儲存只更新設定，不會開始發射。</small><div class="actions">
<button id="save" type="submit">只儲存設定</button><button id="start" type="submit" formaction="/start">儲存並開始授時</button>
</div></form></section>
<section id="device"><div class="panel-head"><h2>網路與裝置</h2><span class="panel-index" aria-hidden="true">NETWORK</span></div>__DEVICE_RESULT__
<p class="network-readout">目前 Wi-Fi：<strong id="net-ssid">—</strong><br>本機 IP：<strong id="net-ip">—</strong><br>目前主機名稱：<strong id="net-host">—</strong></p>
<form method="post" action="/device-name"><input type="hidden" name="csrf" value="__BEACON_FORM_TOKEN__">
<label for="device-name">區網主機名稱</label>
<input id="device-name" name="deviceName" type="text" required maxlength="32" value="__DEVICE_NAME__" autocapitalize="off" spellcheck="false">
<small class="fine-print">使用英文字母、數字或連字號，下次開機生效。控制頁仍可用 IP 開啟。</small>
<div class="actions"><button type="submit">儲存名稱</button></div></form>
<form method="post" action="/wifi-setup" id="portal-form" class="setting-group">
<input type="hidden" name="csrf" value="__BEACON_FORM_TOKEN__">
<button id="open-portal" type="submit" disabled>切換 Wi-Fi</button>
<small id="portal-note" class="fine-print">開啟有密碼的配網熱點，限待機時使用。</small>
<pre id="portal-help" hidden></pre></form>
</section>)HTML";
  p+=R"HTML(<script>
const clock=document.querySelector('#clock');
const cards=Array.from(clock.querySelectorAll('.flip'));
function showClock(stamp,fallback){
 const match=/^(\d{4})-(\d{2})-(\d{2}) (\d{2}):(\d{2}):(\d{2})$/.exec(stamp);
 const digits=match?match.slice(4):['--','--','--'];
 clock.setAttribute('aria-label',match?'台灣時間 '+digits.join(':'):fallback);
 document.querySelector('#clock-date').textContent=match?match[1]+' 年 '+match[2]+' 月 '+match[3]+' 日':fallback;
 cards.forEach((card,i)=>{
   const face=card.querySelector('.face'),old=face.textContent,n=digits[i];
   if(old===n)return;
   card.classList.remove('changing');
   face.textContent=n;
   if(old==='--'||n==='--')return;
   card.querySelector('.out').textContent=old;
   card.querySelector('.in').textContent=n;
   void card.offsetWidth;
   card.classList.add('changing');
 });
}
const ntpForm=document.querySelector('#ntp-form'),ntpButton=document.querySelector('#sync-ntp'),ntpNote=document.querySelector('#ntp-note');
const portalForm=document.querySelector('#portal-form'),portalButton=document.querySelector('#open-portal');
let ntpPosting=false,portalPosting=false,ntpError='';
async function formPost(form){
 const ctl=new AbortController(), timeout=setTimeout(()=>ctl.abort(),4500);
 try{return await fetch(form.action,{method:'POST',body:new URLSearchParams(new FormData(form)),signal:ctl.signal});}
 finally{clearTimeout(timeout);}
}
ntpForm.addEventListener('submit',async e=>{
 e.preventDefault();if(ntpPosting||ntpButton.disabled)return;
 ntpPosting=true;ntpButton.disabled=true;ntpNote.textContent='正在向所選來源要求時間…';
 try{const r=await formPost(ntpForm);ntpError=r.ok?'':await r.text();}
 catch(e){ntpError='未能送出同步，請確認區網連線。';}
 finally{ntpPosting=false;if(ntpError)ntpNote.textContent=ntpError;}
});
portalForm.addEventListener('submit',async e=>{
 e.preventDefault();if(portalPosting||portalButton.disabled)return;
 if(!confirm('切換 Wi-Fi 時，控制頁會暫時離線。現在開啟配網熱點？'))return;
 portalPosting=true;portalButton.disabled=true;
 try{
  const r=await formPost(portalForm);if(!r.ok)throw new Error(await r.text());
  const q=await r.json(),guide=document.querySelector('#portal-help');
  guide.hidden=false;guide.textContent='連到 Wi-Fi：'+q.ssid+'\n臨時密碼：'+q.key+'\n開啟 http://192.168.4.1 選新網路。熱點約開放 3 分鐘。\n換網路後，到路由器的裝置列表查新 IP。';
 }catch(e){document.querySelector('#portal-note').textContent=e.message||'未能開啟配網熱點。';}
 finally{portalPosting=false;}
});
async function poll(){
 const ctl=new AbortController(), deadline=setTimeout(()=>ctl.abort(),3000);
 try{
 const r=await fetch('/status',{cache:'no-store',signal:ctl.signal});if(!r.ok)throw Error();
 const s=await r.json();
 showClock(s.ntp?s.time:'','等待時間同步');
 const busy=!!s.activeMode||s.configBusy;
 ntpButton.disabled=busy||ntpPosting;portalButton.disabled=busy||portalPosting||s.state.startsWith('開機後');
 document.querySelector('#net-ssid').textContent=s.network||'—';
 document.querySelector('#net-ip').textContent=s.ip||'—';
 document.querySelector('#net-host').textContent=s.host||'—';
 if(!ntpPosting){
  const copy={pending:'正在同步，等候 NTP 回應…',success:'已完成這次同步',timeout:'同步逾時，未收到新時間',offline:'Wi-Fi 中斷，未完成這次同步'};
  ntpNote.textContent=ntpError||(copy[s.ntpSync]||'儲存來源並校準裝置時間，不會手動發射。')+(s.lastNtp?'｜上次成功：'+s.lastNtp:'');
 }
 document.querySelector('#dashboard').dataset.state=s.state==='授時中'?'running':'idle';
document.querySelector('#state').textContent=s.state;
document.querySelector('#active-freq').textContent=s.activeMode?
 ((s.state==='授時中'?'正在發射：':'準備發射：')+s.activeMode+(s.pwmHz?'（PWM '+s.pwmHz.toLocaleString('zh-TW')+' Hz）':''))
 : '未發射｜上次選擇：'+s.mode;
const activeZone=s.activeMode?s.activeOffset:(s.mode.startsWith('BPC')?8:s.jjyOffset);
document.querySelector('#active-zone').textContent=(s.activeMode?'本次送出：':'上次選擇的時間：')+
 (activeZone===8?'台灣時間（UTC+8）':activeZone===9?'日本標準時間（UTC+9）':'—')+
 ((s.activeMode||s.mode).startsWith('JJY')?
   ((s.activeMode?s.activeWeakCarrier:s.weakCarrier)?'｜弱段保留載波':'｜相容模式（弱段關閉載波）'):'');
document.querySelector('#start').disabled=busy;document.querySelector('#save').disabled=!!s.activeMode;
document.querySelector('#action-note').textContent=s.activeMode?'正在準備或授時中，請先停止再變更設定。':'只儲存不會發射；手動開始會等下一個整分鐘。';
document.querySelector('#detail').textContent=(s.ntp?'NTP 已同步':'等待 NTP')+(s.activeMode?'｜剩餘 '+Math.max(0,s.remaining)+' 秒':'')+(s.reason&&s.reason!=='—'?'｜'+s.reason:'');
 }catch(e){
 showClock('','裝置連線中斷');
 document.querySelector('#dashboard').dataset.state='offline';
 document.querySelector('#state').textContent='連線中斷';
 document.querySelector('#active-freq').textContent='目前無法確認發射頻率';
 document.querySelector('#active-zone').textContent='—';
 document.querySelector('#detail').textContent='—';
 ntpButton.disabled=true;portalButton.disabled=true;
 document.querySelector('#start').disabled=true;
 document.querySelector('#save').disabled=true;
 document.querySelector('#action-note').textContent='裝置離線，重新連上後才能操作。';
 }finally{clearTimeout(deadline);setTimeout(poll,1000);}
}
const modeSelect=document.querySelector('#mode');
const syncZoneField=()=>{const bpc=modeSelect.value==='2';document.querySelector('#jjy-zone-row').hidden=bpc;document.querySelector('#bpc-note').hidden=!bpc;};
modeSelect.addEventListener('change',syncZoneField);syncZoneField();
const runMode=document.querySelector('#run-mode');
const syncScheduleField=()=>{
 const scheduled=runMode.value==='scheduled';
 document.querySelector('#schedule-row').hidden=!scheduled;
 document.querySelector('#run-help').textContent=scheduled?'每天到指定時間才自動授時。':'開機連上 Wi-Fi 並校時後，自動授時一次。';
};
runMode.addEventListener('change',syncScheduleField);syncScheduleField();
poll();</script></main></html>)HTML";
  p.replace("__BEACON_FORM_TOKEN__",formToken);
  p.replace("__DEVICE_NAME__",deviceName);
  p.replace("__DEVICE_RESULT__",web.arg("device")=="1"?"<p role='status'>主機名稱已儲存，下次開機生效。</p>":"");
  p.replace("__BEACON_VERSION__",VERSION);
  p.replace("__SAVE_RESULT__",web.arg("saved")=="1"?"<p role='status'>設定已儲存。</p>":"");
  web.sendHeader("Cache-Control","no-store");web.send(200,"text/html; charset=utf-8",p);
}
void handleSettings(bool beginTransmission){
  if(!lanRequest(true))return;
  if(state.load()!=0||command.load()!=0){web.send(409,"text/plain","Stop RF first.");return;}
  if(beginTransmission && configBusy.load()){web.send(409,"text/plain","Finish network setup first.");return;}
  if(beginTransmission && !rfReady.load()){web.send(503,"text/plain","PWM unavailable");return;}
  BeaconSettings requested=currentSettings();
  if(!validNumber(web.arg("mode"),0,2,requested.mode)||
     !validNumber(web.arg("minutes"),3,15,requested.minutes)||
     (requested.mode!=2&&!validNumber(web.arg("jjyOffset"),8,9,requested.jjyOffset))){
    web.send(400,"text/plain","Invalid frequency, time zone, or duration");return;
  }
  if(requested.mode!=2){
    int wave;
    if(!validNumber(web.arg("weakCarrier"),0,1,wave)){web.send(400,"text/plain","Invalid JJY waveform.");return;}
    requested.weakCarrier=wave==1;
  }
  requested.schedule=-1;
  const String runMode=web.arg("runMode");
  if(runMode!="immediate" && runMode!="scheduled"){
    web.send(400,"text/plain","Invalid automatic start mode; reload the settings page.");return;
  }
  if(runMode=="scheduled"){
    String s=web.arg("when");int h,mi;
    if(s.length()!=5||s[2]!=':'||!validNumber(s.substring(0,2),0,23,h)||
       !validNumber(s.substring(3),0,59,mi)){web.send(400,"text/plain","Invalid daily time");return;}
    requested.schedule=h*60+mi;
  }
  const uint32_t packed=packSettings(requested);
  if(packed!=savedConfig.load()){
    if(prefs.putUInt("config-v1",packed)!=sizeof(uint32_t)){
      web.send(500,"text/plain","Settings could not be saved.");return;
    }
    savedConfig.store(packed);
  }
  if(beginTransmission){command.store(1);redirectHome();return;}
  web.sendHeader("Location","/?saved=1");
  web.send(303,"text/plain","");
}
void setup(){
  pinMode(RF_PIN,OUTPUT);digitalWrite(RF_PIN,LOW);
  if(LED_PIN>=0){pinMode(LED_PIN,OUTPUT);statusLED(false);}
  Serial.begin(115200);delay(300);
  Serial.printf("RF GPIO: %d; status LED GPIO: %d\n", RF_PIN, LED_PIN);
  prefs.begin("beacon-v2",false);
  ntpSource=constrain(prefs.getInt("ntp-source",0),0,NTP_COUNT-1);
  deviceName=prefs.getString("device-name",DEFAULT_HOST);
  if(!validHost(deviceName))deviceName=DEFAULT_HOST;
  bootName=deviceName;
  WiFi.setHostname(bootName.c_str());
  const uint32_t packed=prefs.getUInt("config-v1",UINT32_MAX);
  const BeaconSettings oldConfig{
    constrain(prefs.getInt("mode",0),0,2),
    constrain(prefs.getInt("minutes",5),3,15),
    constrain(prefs.getInt("schedule",-1),-1,1439),
    prefs.getInt("jjyOffset",9)==8?8:9,false
  };
  savedConfig.store(packed<(1UL<<19)&&validSettings(unpackSettings(packed))?packed:packSettings(oldConfig));
  bootPending.store(currentSettings().schedule<0);
  pass=prefs.getString("admin","");
  if(pass.length()<8){
    char secret[17];snprintf(secret,sizeof(secret),"%08lx%08lx",(unsigned long)esp_random(),(unsigned long)esp_random());
    pass=secret;prefs.putString("admin",pass);
  }
  char token[17];snprintf(token,sizeof(token),"%08lx%08lx",(unsigned long)esp_random(),(unsigned long)esp_random());
  formToken=token;
  Serial.printf("\nSetup AP: JJY-Beacon-ESP32 / %s\nLAN UI: no web login\n",pass.c_str());
  rfReady.store(ledcAttach(RF_PIN,40000,8));
  if(rfReady.load())carrier(false);
  WiFi.mode(WIFI_STA);WiFi.setAutoReconnect(true);
  WiFiManager wm;wm.setDebugOutput(false);wm.setConfigPortalTimeout(180);
  if(!wm.autoConnect("JJY-Beacon-ESP32",pass.c_str())){Serial.println("WiFi setup failed; retrying");WiFi.begin();}
  sntp_set_time_sync_notification_cb(timeUpdated);
  web.on("/",HTTP_GET,home);web.on("/status",HTTP_GET,sendStatus);
  web.on("/ntp",HTTP_POST,handleNtp);
  web.on("/device-name",HTTP_POST,handleDeviceName);
  web.on("/wifi-setup",HTTP_POST,handleWifiPortal);
  web.on("/settings",HTTP_POST,[](){handleSettings(false);});
  web.on("/start",HTTP_POST,[](){handleSettings(true);});
  web.on("/stop",HTTP_POST,[](){if(!lanRequest(true))return;command.store(2);redirectHome();});
  web.begin();
  if(xTaskCreate(rfTask,"beacon-rf",4096,nullptr,3,nullptr)!=pdPASS){
    bootPending.store(false);rfReady.store(false);reason.store(3);carrier(false);
  }
  Serial.print("Web IP: ");Serial.println(WiFi.localIP());
}
void loop(){
  if(portalRequested && (uint32_t)(millis()-portalRequestedAt)>=1800){
    portalRequested=false;
    if(state.load()==0){runWifiPortal();return;}
    portalPass="";configBusy.store(false);
  }
  const bool online=WiFi.status()==WL_CONNECTED;
  const bool becameOnline=online && !wifiOnline.load();
  wifiOnline.store(online);
  if(online){
    const bool resync=requestNtp.exchange(false);
    if(becameOnline || resync) configureNtp();
  }
  if(manualSync==SyncResult::Pending){
    if(generation.load()!=manualGen) manualSync=SyncResult::Success;
    else if(!online) manualSync=SyncResult::Offline;
    else if((uint32_t)(millis()-manualSince)>=SYNC_WAIT_MS) manualSync=SyncResult::Timeout;
    if(manualSync!=SyncResult::Pending)configBusy.store(false);
  }
  web.handleClient();
  static uint32_t retry=0;static IPAddress previous;
  if(!online && millis()-retry>=30000){retry=millis();WiFi.reconnect();}
  if(online && (becameOnline || WiFi.localIP()!=previous)){
    previous=WiFi.localIP();Serial.print("Web IP: ");Serial.println(previous);
  }
  delay(2);
}

