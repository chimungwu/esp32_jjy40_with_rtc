/*
  ESP32-S / NodeMCU-32S Atomic Beacon V2 — chimungwu's JJY project, Arduino C++.
  Arduino-ESP32 3.x; WiFiManager (tzapu).
  Classic ESP32: GPIO26 -> 1k ohm -> small loop coil -> GND.
  ESP32-S2/S3: GPIO7 -> 1k ohm -> small loop coil -> GND.
  Classic ESP32: optional GPIO2 onboard LED, active HIGH by default.
  S2/S3: LED disabled by default; verify your board before enabling.
  JJY uses JST (UTC+9); BPC uses UTC+8; UI uses Taiwan time.
  Sources: https://www.nict.go.jp/en/sts/jjy_signal.html
           https://en.wikipedia.org/wiki/BPC_(time_signal)
  OOK approximation (low amplitude = off), not a certified standard station.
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
constexpr int MODES[]={40000,60000,68500};
constexpr uint32_t MAX_AGE=24UL*60*60*1000;
constexpr uint8_t HIGH_DUTY=128;
WebServer web(80);
Preferences prefs;
String pass;
std::atomic<int> mode{0}, minutes{5}, schedule{-1}, command{0}, state{0}, reason{0};
std::atomic<uint32_t> lastSync{0}, generation{0};
std::atomic<bool> synced{false}, rfReady{false};
std::atomic<int> remaining{0};

bool fresh(){
  return synced.load() && (uint32_t)(millis()-lastSync.load()) < MAX_AGE;
}
void timeUpdated(struct timeval *tv){
  if(tv && tv->tv_sec >= 1704067200){
    lastSync.store(millis()); generation.fetch_add(1); synced.store(true);
  }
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
void carrier(bool on){
  ledcWrite(RF_PIN,on?HIGH_DUTY:0);
  statusLED(on);
}
void rfTask(void *unused){
  time_t target=0,endEpoch=0,previousSecond=0,frameEpoch=-1;
  uint32_t started=0, duration=0, gen=0;
  int selected=0, lastDay=-1, lastScheduleDay=-1;
  bool output=false;
  int8_t frame[60]{};
  auto stop=[&](int why){
    carrier(false); output=false; state.store(0); reason.store(why);
    remaining.store(0); target=0; previousSecond=0; frameEpoch=-1;
  };
  auto arm=[&](time_t now){
    if(!fresh()||!rfReady.load()){stop(2);return;}
    selected=mode.load();
    if(selected<0||selected>2){stop(3);return;}
    carrier(false); output=false;
    if(ledcChangeFrequency(RF_PIN,MODES[selected],8)==0){stop(3);return;}
    target=(now/60+1)*60;
    duration=(uint32_t)minutes.load()*60000UL;
    endEpoch=target+duration/1000;
    gen=generation.load(); reason.store(0); state.store(1);
    remaining.store((int)(target-now));
    previousSecond=0;frameEpoch=-1;
  };
  for(;;){
    timeval tv{}; gettimeofday(&tv,nullptr);
    time_t now=tv.tv_sec;
    int cmd=command.exchange(0);
    if(cmd==2) stop(1);
    else if(cmd==1 && state.load()==0) arm(now);

    if(fresh()){
      tm taiwan=zoneTime(now,8);
      int day=(taiwan.tm_year+1900)*1000+taiwan.tm_yday;
      int minute=taiwan.tm_hour*60+taiwan.tm_min;
      if(day!=lastDay) lastDay=day;
      if(cmd!=2 && state.load()==0 && schedule.load()==minute &&
         lastScheduleDay!=day){
        lastScheduleDay=day; arm(now);
      }
    }

    int s=state.load();
    if(s!=0 && (!fresh()||generation.load()!=gen)){stop(2);s=0;}
    if(s==1){
      remaining.store((int)(target-now));
      if(now>=target){
        // Never begin a partial frame if the task missed the boundary.
        if(now!=target||tv.tv_usec>30000){stop(4);s=0;}
        else {started=millis();state.store(2);s=2;}
      }
    }
    if(s==2){
      if(now>=endEpoch || (uint32_t)(millis()-started)>=duration+1000){
        stop(5);
      }else if(now<target || (previousSecond && (now<previousSecond||now>previousSecond+1))){
        stop(4);
      }else{
        const int cycle=selected==2?20:60;
        time_t base=now-now%cycle;
        if(base!=frameEpoch){
          tm t=zoneTime(base,selected==2?8:9);
          if(selected==2) bpcFrame(t,frame); else jjyFrame(t,frame);
          frameEpoch=base;
        }
        int8_t symbol=frame[now%cycle];
        int us=tv.tv_usec;
        bool high= selected==2 ? (symbol<0||us>=(symbol+1)*100000)
                              : us<(symbol<0?200000:(symbol?500000:800000));
        if(high!=output){carrier(high);output=high;}
        previousSecond=now;
        remaining.store((int)(endEpoch-now));
      }
    }
    // RF edges are derived from absolute wall-clock phase, not accumulated delay.
    vTaskDelay(1);
  }
}

bool auth(){
  if(web.authenticate("admin",pass.c_str())) return true;
  web.requestAuthentication();return false;
}
bool validNumber(const String &s,int lo,int hi,int &out){
  if(!s.length()||s.length()>5) return false;
  for(unsigned i=0;i<s.length();i++) if(s[i]<'0'||s[i]>'9') return false;
  out=s.toInt();return out>=lo&&out<=hi;
}
void redirectHome(){web.sendHeader("Location","/");web.send(303,"text/plain","");}
const char *stateName(){
  switch(state.load()){case 1:return "等待整分鐘";case 2:return "授時中";default:return "待機";}
}
const char *reasonName(){
  switch(reason.load()){
    case 1:return "手動停止"; case 2:return "NTP 不新鮮或校時更新";
    case 3:return "PWM 設定失敗";case 4:return "時間邊界異常";
    case 5:return "本次發射結束（不代表手錶收訊成功）";default:return "—";
  }
}
void sendStatus(){
  if(!auth())return;
  tm t=zoneTime(time(nullptr),8);char stamp[32]="--";
  if(fresh())strftime(stamp,sizeof(stamp),"%Y-%m-%d %H:%M:%S",&t);
  String json="{\"time\":\""+String(stamp)+"\",\"state\":\""+stateName()+
    "\",\"ntp\":"+(fresh()?"true":"false")+
    ",\"remaining\":"+String(remaining.load())+",\"reason\":\""+reasonName()+"\"}";
  web.sendHeader("Cache-Control","no-store");
  web.send(200,"application/json; charset=utf-8",json);
}
void home(){
  if(!auth())return;
  String p=R"HTML(<!doctype html><html lang="zh-Hant"><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>阿銘的電波校時器 V2</title>
<style>body{font:16px system-ui,sans-serif;background:#edf3f7;color:#173042;margin:0;padding:20px}
main{max-width:560px;margin:auto}section{background:white;border-radius:15px;padding:18px;margin:12px 0}
h1{font-size:25px}h2{font-size:18px}label{display:block;margin:14px 0 6px}
select,input,button{font:inherit;padding:10px;border:1px solid #bacbd6;border-radius:8px;box-sizing:border-box}
select,input{width:100%}button{background:#146b7d;color:white;cursor:pointer}button.stop{background:#a33b3b}
small{color:#536b7a}form{margin:8px 0}#state{font-size:24px;font-weight:700}</style>
<main><h1>📡 電波校時器 V2</h1><section><small>台灣時間 UTC+8</small><h2 id="clock">--</h2>
<div id="state">--</div><p id="detail">--</p>
<form method="post" action="/start"><button>開始授時</button></form>
<form method="post" action="/stop"><button class="stop">停止發射</button></form></section>
<section><h2>授時設定</h2><form method="post" action="/settings">
<label>授時模式</label><select name="mode">)HTML";
  const char *names[]={"JJY 40 kHz（日本）","JJY 60 kHz（日本）","BPC 68.5 kHz（UTC+8，實驗）"};
  for(int i=0;i<3;i++)p+="<option value='"+String(i)+"'"+(mode.load()==i?" selected":"")+">"+names[i]+"</option>";
  p+="</select><label>發射時間（分鐘，3–15）</label><input name='minutes' type='number' min='3' max='15' required value='"+String(minutes.load())+"'>";
  int sc=schedule.load();char hhmm[6]="03:00";
  if(sc>=0)snprintf(hhmm,sizeof(hhmm),"%02d:%02d",sc/60,sc%60);
  p+="<label><input style='width:auto' type='checkbox' name='daily' "+String(sc>=0?"checked":"")+"> 每日定時授時（台灣時間）</label>";
  p+="<input type='time' name='when' value='"+String(hhmm)+"'><p><button>儲存設定</button></p></form>";
  p+=R"HTML(<small>只在待機時變更設定。開始後等到下一個整分鐘；發射完成不代表接收成功。請靠近手錶測試。</small></section>
<script>async function poll(){try{let r=await fetch('/status',{cache:'no-store'});if(!r.ok)throw Error();
let s=await r.json();document.querySelector('#clock').textContent=s.time;
document.querySelector('#state').textContent=s.state;
document.querySelector('#detail').textContent=(s.ntp?'NTP 已同步':'等待 NTP')+'｜剩餘 '+Math.max(0,s.remaining)+' 秒｜'+s.reason;
}catch(e){document.querySelector('#state').textContent='連線中斷';} }
poll();setInterval(poll,1000);</script></main></html>)HTML";
  web.sendHeader("Cache-Control","no-store");web.send(200,"text/html; charset=utf-8",p);
}
void settings(){
  if(!auth())return;
  if(state.load()!=0||command.load()!=0){web.send(409,"text/plain","Stop RF first.");return;}
  int m,d,sc=-1;
  if(!validNumber(web.arg("mode"),0,2,m)||!validNumber(web.arg("minutes"),3,15,d)){
    web.send(400,"text/plain","Invalid settings");return;
  }
  if(web.hasArg("daily")){
    String s=web.arg("when");int h,mi;
    if(s.length()!=5||s[2]!=':'||!validNumber(s.substring(0,2),0,23,h)||
       !validNumber(s.substring(3),0,59,mi)){web.send(400,"text/plain","Invalid time");return;}
    sc=h*60+mi;
  }
  prefs.putInt("mode",m);prefs.putInt("minutes",d);prefs.putInt("schedule",sc);
  mode.store(m);minutes.store(d);schedule.store(sc);redirectHome();
}
void setup(){
  pinMode(RF_PIN,OUTPUT);digitalWrite(RF_PIN,LOW);
  if(LED_PIN>=0){pinMode(LED_PIN,OUTPUT);statusLED(false);}
  Serial.begin(115200);delay(300);
  Serial.printf("RF GPIO: %d; status LED GPIO: %d\n", RF_PIN, LED_PIN);
  prefs.begin("beacon-v2",false);
  mode.store(constrain(prefs.getInt("mode",0),0,2));
  minutes.store(constrain(prefs.getInt("minutes",5),3,15));
  schedule.store(constrain(prefs.getInt("schedule",-1),-1,1439));
  pass=prefs.getString("admin","");
  if(pass.length()<8){
    char secret[17];snprintf(secret,sizeof(secret),"%08lx%08lx",(unsigned long)esp_random(),(unsigned long)esp_random());
    pass=secret;prefs.putString("admin",pass);
  }
  Serial.printf("\nWeb login: admin / %s\nSetup AP: JJY-Beacon-ESP32 (same password)\n",pass.c_str());
  rfReady.store(ledcAttach(RF_PIN,40000,8));
  if(rfReady.load())carrier(false);
  WiFi.mode(WIFI_STA);WiFi.setAutoReconnect(true);
  WiFiManager wm;wm.setConfigPortalTimeout(180);
  if(!wm.autoConnect("JJY-Beacon-ESP32",pass.c_str())){Serial.println("WiFi setup failed; retrying");WiFi.begin();}
  sntp_set_time_sync_notification_cb(timeUpdated);
  configTime(0,0,"time.stdtime.gov.tw","time.google.com","pool.ntp.org");
  web.on("/",HTTP_GET,home);web.on("/status",HTTP_GET,sendStatus);
  web.on("/settings",HTTP_POST,settings);
  web.on("/start",HTTP_POST,[](){
    if(!auth())return;
    if(!fresh()||!rfReady.load()){web.send(503,"text/plain","NTP or PWM unavailable");return;}
    if(state.load()!=0||command.load()!=0){web.send(409,"text/plain","Already active");return;}
    command.store(1);redirectHome();
  });
  web.on("/stop",HTTP_POST,[](){if(!auth())return;command.store(2);redirectHome();});
  web.begin();
  if(xTaskCreate(rfTask,"beacon-rf",4096,nullptr,3,nullptr)!=pdPASS){
    rfReady.store(false);reason.store(3);carrier(false);
  }
  Serial.print("Web IP: ");Serial.println(WiFi.localIP());
}
void loop(){
  web.handleClient();
  static uint32_t retry=0;static IPAddress previous;
  if(WiFi.status()!=WL_CONNECTED && millis()-retry>=30000){retry=millis();WiFi.reconnect();}
  if(WiFi.status()==WL_CONNECTED && WiFi.localIP()!=previous){
    previous=WiFi.localIP();Serial.print("Web IP: ");Serial.println(previous);
  }
  delay(2);
}
