/*
  ESP32-S / NodeMCU-32S Atomic Beacon V2 — chimungwu's JJY project, Arduino C++.
  Arduino-ESP32 3.x; WiFiManager (tzapu).
  Classic ESP32: GPIO26 -> 1k ohm -> small loop coil -> GND.
  ESP32-S2/S3: GPIO7 -> 1k ohm -> small loop coil -> GND.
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
constexpr char VERSION[]="2.0.4";
constexpr int MODES[]={40000,60000,68500};
constexpr const char *MODE_LABELS[]={"JJY 40 kHz","JJY 60 kHz","BPC 68.5 kHz（實驗）"};
constexpr uint32_t MAX_AGE=24UL*60*60*1000;
// For a 0/3.3 V rectangular wave, fundamental magnitude scales as sin(pi*duty).
// At 8-bit resolution, 8/256 vs 128/256 gives sin(pi/32) / sin(pi/2) ~= 9.8%.
// The GPIO peak voltage does not change. Coil field, harmonics and timing must be measured.
constexpr uint8_t HIGH_DUTY=128, JJY_WEAK_DUTY=8;
WebServer web(80);
Preferences prefs;
String pass, formToken;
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
std::atomic<bool> synced{false}, rfReady{false};
std::atomic<int> remaining{0}, activeMode{-1}, activeOffset{0};
std::atomic<uint32_t> pwmHz{0};
std::atomic<bool> activeWeakCarrier{false};

bool fresh(){
  return synced.load() && (uint32_t)(millis()-lastSync.load()) < MAX_AGE;
}
void timeUpdated(struct timeval *tv){
  if(tv && tv->tv_sec >= 1704067200){
    lastSync.store(millis()); generation.fetch_add(1); synced.store(true);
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
  configTime(0,0,"time.stdtime.gov.tw","time.google.com","pool.ntp.org");
}
void rfWake(void *task){xTaskNotifyGive(static_cast<TaskHandle_t>(task));}

void rfTask(void *unused){
  const auto self=xTaskGetCurrentTaskHandle();
  esp_timer_handle_t timer=nullptr;
  esp_timer_create_args_t args{};
  args.callback=rfWake; args.arg=self; args.dispatch_method=ESP_TIMER_TASK; args.name="beacon-edge";
  if(esp_timer_create(&args,&timer)!=ESP_OK){rfReady.store(false);reason.store(3);carrier(false);vTaskDelete(nullptr);return;}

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
    if(cmd==2) stop(1);
    else if(cmd==1 && state.load()==0) start(config);

    if(cmd!=2 && state.load()==0 && config.schedule>=0 && fresh()){
      tm taiwan=zoneTime(time(nullptr),8);
      int day=(taiwan.tm_year+1900)*1000+taiwan.tm_yday;
      if(config.schedule==taiwan.tm_hour*60+taiwan.tm_min && lastScheduleDay!=day){
        lastScheduleDay=day;start(config);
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
  switch(state.load()){case 1:return "等待整分鐘";case 2:return "授時中";case 3:return "等待最新 NTP";default:return "待機";}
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
    ",\"activeWeakCarrier\":"+String(activeWeakCarrier.load()?"true":"false")+"}";
  web.sendHeader("Cache-Control","no-store");
  web.send(200,"application/json; charset=utf-8",json);
}
void home(){
  if(!lanRequest())return;
  const BeaconSettings config=currentSettings();
  String p=R"HTML(<!doctype html><html lang="zh-Hant"><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>阿銘的電波校時器 V2</title>
<style>body{font:16px system-ui,sans-serif;background:#edf3f7;color:#173042;margin:0;padding:20px}
main{max-width:560px;margin:auto}section{background:white;border-radius:15px;padding:18px;margin:12px 0}
h1{font-size:25px}h2{font-size:18px}label{display:block;margin:14px 0 6px}
select,input,button{font:inherit;padding:10px;border:1px solid #bacbd6;border-radius:8px;box-sizing:border-box}
select,input{width:100%}button{background:#146b7d;color:white;cursor:pointer}button.stop{background:#a33b3b}
small{color:#536b7a}form{margin:8px 0}#state{font-size:24px;font-weight:700}</style>
<main><h1>📡 電波校時器</h1><small>韌體 v__BEACON_VERSION__</small><section><small>台灣時間 UTC+8</small><h2 id="clock">--</h2>
<div id="state">--</div><p><strong id="active-freq">讀取發射狀態…</strong></p><p id="active-zone">--</p><p id="detail">--</p>
<form method="post" action="/stop"><input type="hidden" name="csrf" value="__BEACON_FORM_TOKEN__"><button class="stop">停止發射</button></form></section>
<section><h2>授時設定</h2>__SAVE_RESULT__
<form method="post" action="/settings"><input type="hidden" name="csrf" value="__BEACON_FORM_TOKEN__">
<label for="mode">要發射的頻率</label><select id="mode" name="mode" required>)HTML";
  for(int i=0;i<3;i++)p+="<option value='"+String(i)+"'"+(config.mode==i?" selected":"")+">"+MODE_LABELS[i]+"</option>";
  p+="</select><div id='jjy-zone-row'><label for='jjy-zone'>JJY 送出的時間</label><select id='jjy-zone' name='jjyOffset'>";
  p+="<option value='9'"+String(config.jjyOffset==9?" selected":"")+">日本標準時間（UTC+9）</option>";
  p+="<option value='8'"+String(config.jjyOffset==8?" selected":"")+">台灣時間（UTC+8，給使用日本時間設定的錶）</option>";
  p+="</select><label for='jjy-wave'>JJY 波形</label><select id='jjy-wave' name='weakCarrier'>";
  p+="<option value='0'"+String(!config.weakCarrier?" selected":"")+">相容模式：弱段關閉載波（OOK）</option>";
  p+="<option value='1'"+String(config.weakCarrier?" selected":"")+">比較模式：弱段保留弱載波</option>";
  p+="</select></div>";
  p+="<label>發射時間（分鐘，3–15）</label><input name='minutes' type='number' min='3' max='15' required value='"+String(config.minutes)+"'>";
  int sc=config.schedule;char hhmm[6]="03:00";
  if(sc>=0)snprintf(hhmm,sizeof(hhmm),"%02d:%02d",sc/60,sc%60);
  p+="<label><input style='width:auto' type='checkbox' name='daily' "+String(sc>=0?"checked":"")+"> 每日定時授時（台灣時間）</label>";
  p+="<input type='time' name='when' value='"+String(hhmm)+"'>";
  p+=R"HTML(<p><button id="save" type="submit">儲存設定</button> <button id="start" type="submit" formaction="/start">儲存並開始授時</button></p></form>)HTML";
  p+=R"HTML(<small>「儲存設定」不會發射；開始後等下一個整分鐘。BPC 固定使用台灣時間。只在待機時可儲存。</small></section>
<script>async function poll(){try{let r=await fetch('/status',{cache:'no-store'});if(!r.ok)throw Error();
let s=await r.json();document.querySelector('#clock').textContent=s.time;
document.querySelector('#state').textContent=s.state;
document.querySelector('#active-freq').textContent=s.activeMode?
 ((s.state==='授時中'?'正在發射：':'準備發射：')+s.activeMode+(s.pwmHz?'（PWM '+s.pwmHz.toLocaleString('zh-TW')+' Hz）':''))
 : '未發射｜上次選擇：'+s.mode;
const activeZone=s.activeMode?s.activeOffset:(s.mode.startsWith('BPC')?8:s.jjyOffset);
document.querySelector('#active-zone').textContent=(s.activeMode?'本次送出：':'上次選擇的時間：')+
 (activeZone===8?'台灣時間（UTC+8）':activeZone===9?'日本標準時間（UTC+9）':'—')+
 ((s.activeMode||s.mode).startsWith('JJY')?
   ((s.activeMode?s.activeWeakCarrier:s.weakCarrier)?'｜弱段保留載波':'｜相容模式（弱段關閉載波）'):'');
document.querySelector('#start').disabled=!!s.activeMode;document.querySelector('#save').disabled=!!s.activeMode;
document.querySelector('#detail').textContent=(s.ntp?'NTP 已同步':'等待 NTP')+'｜剩餘 '+Math.max(0,s.remaining)+' 秒｜'+s.reason;
}catch(e){document.querySelector('#state').textContent='連線中斷';document.querySelector('#active-freq').textContent='目前無法確認發射頻率';document.querySelector('#active-zone').textContent='—';} }
const modeSelect=document.querySelector('#mode');
const syncZoneField=()=>{document.querySelector('#jjy-zone-row').hidden=modeSelect.value==='2';};
modeSelect.addEventListener('change',syncZoneField);syncZoneField();
poll();setInterval(poll,1000);</script></main></html>)HTML";
  p.replace("__BEACON_FORM_TOKEN__",formToken);
  p.replace("__BEACON_VERSION__",VERSION);
  p.replace("__SAVE_RESULT__",web.arg("saved")=="1"?"<p role='status'>設定已儲存。</p>":"");
  web.sendHeader("Cache-Control","no-store");web.send(200,"text/html; charset=utf-8",p);
}
void handleSettings(bool beginTransmission){
  if(!lanRequest(true))return;
  if(state.load()!=0||command.load()!=0){web.send(409,"text/plain","Stop RF first.");return;}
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
  if(web.hasArg("daily")){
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
  const uint32_t packed=prefs.getUInt("config-v1",UINT32_MAX);
  const BeaconSettings oldConfig{
    constrain(prefs.getInt("mode",0),0,2),
    constrain(prefs.getInt("minutes",5),3,15),
    constrain(prefs.getInt("schedule",-1),-1,1439),
    prefs.getInt("jjyOffset",9)==8?8:9,false
  };
  savedConfig.store(packed<(1UL<<19)&&validSettings(unpackSettings(packed))?packed:packSettings(oldConfig));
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
  WiFiManager wm;wm.setConfigPortalTimeout(180);
  if(!wm.autoConnect("JJY-Beacon-ESP32",pass.c_str())){Serial.println("WiFi setup failed; retrying");WiFi.begin();}
  sntp_set_time_sync_notification_cb(timeUpdated);
  configureNtp();
  web.on("/",HTTP_GET,home);web.on("/status",HTTP_GET,sendStatus);
  web.on("/settings",HTTP_POST,[](){handleSettings(false);});
  web.on("/start",HTTP_POST,[](){handleSettings(true);});
  web.on("/stop",HTTP_POST,[](){if(!lanRequest(true))return;command.store(2);redirectHome();});
  web.begin();
  if(xTaskCreate(rfTask,"beacon-rf",4096,nullptr,3,nullptr)!=pdPASS){
    rfReady.store(false);reason.store(3);carrier(false);
  }
  Serial.print("Web IP: ");Serial.println(WiFi.localIP());
}
void loop(){
  if(requestNtp.exchange(false) && WiFi.status()==WL_CONNECTED) configureNtp();
  web.handleClient();
  static uint32_t retry=0;static IPAddress previous;
  if(WiFi.status()!=WL_CONNECTED && millis()-retry>=30000){retry=millis();WiFi.reconnect();}
  if(WiFi.status()==WL_CONNECTED && WiFi.localIP()!=previous){
    previous=WiFi.localIP();Serial.print("Web IP: ");Serial.println(previous);
  }
  delay(2);
}

