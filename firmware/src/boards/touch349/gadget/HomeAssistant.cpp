#ifdef BOARD_TOUCH349

#include "HomeAssistant.h"
#include <ESPmDNS.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <mqtt_client.h>
#include "../../../core/Board.h"
#include "../../../core/net.h"
#include "../../../core/state.h"
#include "Gadget.h"
#include "Noise.h"
#include "Radio.h"
#include "Settings.h"
#include "Theme.h"

#define DISCOVERY_PREFIX "homeassistant"
#define STATE_POLL_MS 500
#define RETRY_MS 30000          // a broker name that did not resolve: try again after this
#define FULL_STATE_MS 600000UL  // every state again now and then (a broker restarted without persistence)

static esp_mqtt_client_handle_t client = nullptr;
static String conf_key;          // settings the client was started with; a change restarts it
static String base;              // phosphor/<name>
static uint32_t retry_ms = 0;
static volatile bool connected = false;
static volatile bool announce_due = false;  // send discovery + every state (new connection, Home Assistant restarted)
static volatile int refused = 0;            // the broker's CONNACK code of the last refusal (5 = not authorized)
static char status_text[48] = "off";
static uint32_t settings_ver = 0;
static uint32_t poll_ms = 0, full_ms = 0;
static bool poll_now = false;

// Incoming messages, from the MQTT task to the loop.
struct Inbox {
  char topic[96];
  char data[96];
};
static QueueHandle_t inbox = nullptr;

// Last published value of each state topic, so only changes go out.
struct Last {
  String topic, value;
};
static Last last[24];
static int n_last = 0;

static void setStatus(const char *s) { strlcpy(status_text, s, sizeof(status_text)); }

static String jsonEsc(const String &s)
{
  String out;
  out.reserve(s.length() + 4);
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '"' || c == '\\') out += '\\';
    if ((uint8_t)c < 0x20) continue;
    out += c;
  }
  return out;
}

static void publish(const String &topic, const String &payload, bool retain = true)
{
  if (!client || !connected) return;
  // enqueue: the MQTT task sends it, so a slow broker never holds up the screen
  esp_mqtt_client_enqueue(client, topic.c_str(), payload.c_str(), payload.length(), 0, retain, true);
}

// A state topic, sent when it changed since the last time (or always with force).
static void publishState(const char *entity, const String &value, bool force)
{
  String topic = base + "/" + entity + "/state";
  for (int i = 0; i < n_last; i++) {
    if (last[i].topic == topic) {
      if (!force && last[i].value == value) return;
      last[i].value = value;
      publish(topic, value);
      return;
    }
  }
  if (n_last < (int)(sizeof(last) / sizeof(last[0]))) last[n_last++] = { topic, value };
  publish(topic, value);
}

// ---------------------------------------------------------------------------------------------------------------------
// Discovery
// ---------------------------------------------------------------------------------------------------------------------

static String device()
{
  return String("\"dev\":{\"ids\":[\"") + state.name + "\"],\"name\":\"" + state.name +
         "\",\"mf\":\"Waveshare\",\"mdl\":\"ESP32-S3-Touch-LCD-3.49\",\"sw\":\"Phosphor " + FW_VERSION +
         "\",\"cu\":\"http://" + Net_Ip() + "/\"}";
}

// One entity: comp is the Home Assistant platform, obj the entity key in the topics, extra the platform's own fields.
// With cmd, the entity takes commands on ~/<obj>/set; with stat, it reads ~/<obj>/state.
static void announce(const char *comp, const char *obj, const char *name, const String &extra, bool cmd = true,
                     bool stat = true)
{
  String p = String("{\"~\":\"") + base + "\",\"name\":\"" + name + "\",\"uniq_id\":\"" + state.name + "_" + obj +
             "\",\"avty_t\":\"~/status\",";
  if (cmd) p += String("\"cmd_t\":\"~/") + obj + "/set\",";
  if (stat) p += String("\"stat_t\":\"~/") + obj + "/state\",";
  if (extra.length()) p += extra + ",";
  p += device() + "}";
  publish(String(DISCOVERY_PREFIX "/") + comp + "/" + state.name + "/" + obj + "/config", p);
}

// The station names as select options; a name that is already taken gets its number after it.
static String stationOption(int i)
{
  String name = settings::station(i).name;
  for (int k = 0; k < i; k++) {
    if (settings::station(k).name == name) return name + " (" + (i + 1) + ")";
  }
  return name;
}

static void announceAll()
{
  announce("switch", "noise", "Noise", "\"ic\":\"mdi:waveform\"");
  announce("select", "noise_preset", "Noise color", "\"ic\":\"mdi:palette\",\"ops\":[\"white\",\"pink\",\"brown\",\"custom\"]");
  announce("number", "noise_sleep", "Noise sleep timer",
           "\"ic\":\"mdi:timer-sand\",\"min\":0,\"max\":240,\"step\":5,\"unit_of_meas\":\"min\",\"mode\":\"box\"");

  announce("switch", "radio", "Radio", "\"ic\":\"mdi:radio\"");
  String ops;
  for (int i = 0; i < settings::stationCount(); i++) ops += (i ? ",\"" : "\"") + jsonEsc(stationOption(i)) + "\"";
  announce("select", "station", "Station", "\"ic\":\"mdi:radio-tower\",\"ops\":[" + ops + "]");
  announce("button", "next_station", "Next station", "\"ic\":\"mdi:skip-next\"", true, false);
  announce("sensor", "now_playing", "Now playing", "\"ic\":\"mdi:music-note\"", false);
  announce("number", "volume", "Volume",
           "\"ic\":\"mdi:volume-high\",\"min\":0,\"max\":100,\"step\":1,\"unit_of_meas\":\"%\",\"mode\":\"slider\"");

  ops = "";
  for (int i = 0; i < Gadget_PageCount(); i++) ops += (i ? ",\"" : "\"") + String(Gadget_RingKey(i)) + "\"";
  announce("select", "page", "Page", "\"ic\":\"mdi:book-open-page-variant\",\"ops\":[" + ops + "]");
  ops = "";
  for (int i = 0; i < theme::COUNT; i++) ops += (i ? ",\"" : "\"") + String(theme::def((theme::Id)i).key) + "\"";
  announce("select", "theme", "Theme", "\"ic\":\"mdi:palette-swatch\",\"ent_cat\":\"config\",\"ops\":[" + ops + "]");
  announce("light", "display", "Display",
           "\"ic\":\"mdi:monitor\",\"bri_cmd_t\":\"~/brightness/set\",\"bri_stat_t\":\"~/brightness/state\",\"bri_scl\":100");

  announce("switch", "alarm", "Alarm", "\"ic\":\"mdi:alarm\"");
  announce("text", "alarm_time", "Alarm time", "\"ic\":\"mdi:clock-outline\",\"min\":4,\"max\":5,\"pattern\":\"[0-2]?[0-9]:[0-5][0-9]\"");
  announce("binary_sensor", "alarm_ringing", "Alarm ringing", "\"ic\":\"mdi:alarm-bell\",\"pl_on\":\"ON\",\"pl_off\":\"OFF\"", false);
  announce("button", "alarm_stop", "Stop alarm", "\"ic\":\"mdi:alarm-off\"", true, false);

  announce("sensor", "battery", "Battery", "\"dev_cla\":\"battery\",\"unit_of_meas\":\"%\",\"stat_cla\":\"measurement\"", false);
  announce("binary_sensor", "charging", "Charging", "\"dev_cla\":\"battery_charging\",\"pl_on\":\"ON\",\"pl_off\":\"OFF\"", false);
  announce("sensor", "rssi", "Wi-Fi signal",
           "\"dev_cla\":\"signal_strength\",\"unit_of_meas\":\"dBm\",\"stat_cla\":\"measurement\",\"ent_cat\":\"diagnostic\"", false);
}

// ---------------------------------------------------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------------------------------------------------

static const char *onOff(bool on) { return on ? "ON" : "OFF"; }

static void publishStates(bool force)
{
  publishState("noise", onOff(Noise_On()), force);
  publishState("noise_preset", Noise_PresetName(), force);
  publishState("noise_sleep", String(Noise_SleepMin()), force);
  publishState("radio", onOff(Radio_On()), force);
  publishState("station", stationOption(Radio_Station()), force);
  publishState("now_playing", Radio_On() ? Radio_Title() : String(""), force);
  publishState("volume", String(Radio_Volume()), force);
  const char *page = Gadget_PageKey();
  publishState("page", *page ? page : "None", force);  // "None": an app, a message or an image is on screen
  publishState("theme", theme::def().key, force);
  publishState("display", onOff(board().displayOn() == 1), force);
  publishState("brightness", String(board().brightness()), force);
  int h, m;
  bool on, ring;
  Gadget_Alarm(h, m, on, ring);
  char hm[8];
  snprintf(hm, sizeof(hm), "%02d:%02d", h, m);
  publishState("alarm", onOff(on), force);
  publishState("alarm_time", hm, force);
  publishState("alarm_ringing", onOff(ring), force);
  if (state.batt_pct >= 0) publishState("battery", String(state.batt_pct), force);
  publishState("charging", onOff(state.charging), force);
  static int rssi_sent = 0;  // the signal wobbles by a few dB all the time: only steps of 5 go out
  int rssi = Net_Rssi();
  if (force || abs(rssi - rssi_sent) >= 5) {
    rssi_sent = rssi;
    publishState("rssi", String(rssi), force);
  }
}

// ---------------------------------------------------------------------------------------------------------------------
// Commands: each one is turned into a Gadget_Command (the HTTP /cmd path)
// ---------------------------------------------------------------------------------------------------------------------

static void runCommand(const String &entity, String v)
{
  v.trim();
  bool on = v.equalsIgnoreCase("ON");
  if (entity == "noise") Gadget_Command("noise", on ? "on" : "off");
  else if (entity == "noise_preset") {
    v.toLowerCase();
    if (v == "white" || v == "pink" || v == "brown") Gadget_Command("noise", v);  // "custom" is drawn on the board
  } else if (entity == "noise_sleep") Gadget_Command("noise", "sleep=" + String(v.toInt()));
  else if (entity == "radio") {
    if (!on) Gadget_Command("radio", "stop");
    else if (!Radio_On()) Gadget_Command("radio", String(Radio_Station()));
  } else if (entity == "station") {
    for (int i = 0; i < settings::stationCount(); i++) {
      if (stationOption(i) == v) Gadget_Command("radio", String(i));
    }
  } else if (entity == "next_station") Gadget_Command("radio", "next");
  else if (entity == "volume") Gadget_Command("vol", String((int)lroundf(v.toFloat())));
  else if (entity == "page") Gadget_Command("page", v);
  else if (entity == "theme") Gadget_Command("theme", v);
  else if (entity == "display") Gadget_Command("display", on ? "on" : "off");
  else if (entity == "brightness") Gadget_Command("bright", v);
  else if (entity == "alarm") Gadget_Command("alarm", on ? "on" : "off");
  else if (entity == "alarm_time") {
    if (v.indexOf(':') > 0) Gadget_Command("alarm", v);
  } else if (entity == "alarm_stop") Gadget_Command("alarm", "stop");
}

static void handleInbox()
{
  Inbox msg;
  while (inbox && xQueueReceive(inbox, &msg, 0) == pdTRUE) {
    String topic = msg.topic;
    if (topic == DISCOVERY_PREFIX "/status") {
      if (!strcmp(msg.data, "online")) announce_due = true;  // Home Assistant restarted: it needs discovery again
      continue;
    }
    // phosphor/<name>/<entity>/set
    if (!topic.startsWith(base + "/") || !topic.endsWith("/set")) continue;
    String entity = topic.substring(base.length() + 1, topic.length() - 4);
    Serial.printf("mqtt: %s = %s\n", entity.c_str(), msg.data);
    runCommand(entity, msg.data);
    poll_now = true;
  }
}

// ---------------------------------------------------------------------------------------------------------------------
// Connection
// ---------------------------------------------------------------------------------------------------------------------

// MQTT task: no gadget state is touched here.
static void onEvent(void *, esp_event_base_t, int32_t id, void *data)
{
  esp_mqtt_event_handle_t ev = (esp_mqtt_event_handle_t)data;
  switch ((esp_mqtt_event_id_t)id) {
    case MQTT_EVENT_CONNECTED:
      connected = true;
      refused = 0;
      esp_mqtt_client_subscribe(ev->client, (base + "/+/set").c_str(), 0);
      esp_mqtt_client_subscribe(ev->client, DISCOVERY_PREFIX "/status", 0);
      announce_due = true;
      break;
    case MQTT_EVENT_DISCONNECTED:
      connected = false;
      break;
    case MQTT_EVENT_ERROR:
      if (ev->error_handle && ev->error_handle->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED)
        refused = ev->error_handle->connect_return_code;
      break;
    case MQTT_EVENT_DATA:
      if (ev->current_data_offset == 0 && ev->data_len == ev->total_data_len && inbox) {
        Inbox msg;
        int tl = min(ev->topic_len, (int)sizeof(msg.topic) - 1), dl = min(ev->data_len, (int)sizeof(msg.data) - 1);
        memcpy(msg.topic, ev->topic, tl);
        msg.topic[tl] = 0;
        memcpy(msg.data, ev->data, dl);
        msg.data[dl] = 0;
        xQueueSend(inbox, &msg, 0);
      }
      break;
    default:
      break;
  }
}

static void stopClient()
{
  if (!client) return;
  esp_mqtt_client_stop(client);
  esp_mqtt_client_destroy(client);
  client = nullptr;
  connected = false;
}

static void startClient()
{
  String host = settings::mqttHost();
  // A broker named *.local is looked up over mDNS here (the IDF resolver may not do mDNS).
  if (host.endsWith(".local")) {
    IPAddress ip = MDNS.queryHost(host.substring(0, host.length() - 6), 2000);
    if (ip == IPAddress((uint32_t)0)) {
      setStatus("broker name not found");
      Serial.printf("mqtt: %s did not resolve\n", host.c_str());
      return;
    }
    host = ip.toString();
  }
  base = "phosphor/" + state.name;
  static String will_topic, client_id;
  will_topic = base + "/status";
  client_id = state.name;
  String user = settings::mqttUser(), pass = settings::mqttPass();

  esp_mqtt_client_config_t cfg = {};
  cfg.broker.address.hostname = host.c_str();
  cfg.broker.address.port = settings::mqttPort();
  cfg.broker.address.transport = MQTT_TRANSPORT_OVER_TCP;
  cfg.credentials.client_id = client_id.c_str();
  if (user.length()) cfg.credentials.username = user.c_str();
  if (pass.length()) cfg.credentials.authentication.password = pass.c_str();
  cfg.session.last_will.topic = will_topic.c_str();
  cfg.session.last_will.msg = "offline";
  cfg.session.last_will.msg_len = 7;
  cfg.session.last_will.retain = 1;
  cfg.session.keepalive = 30;
  cfg.network.reconnect_timeout_ms = 10000;
  cfg.buffer.size = 4096;  // the station list goes out in one discovery message
  cfg.buffer.out_size = 4096;
  client = esp_mqtt_client_init(&cfg);  // copies the strings
  if (!client) {
    setStatus("could not start");
    return;
  }
  esp_mqtt_client_register_event(client, MQTT_EVENT_ANY, onEvent, nullptr);
  if (esp_mqtt_client_start(client) != ESP_OK) {
    esp_mqtt_client_destroy(client);
    client = nullptr;
    setStatus("could not start");
    return;
  }
  Serial.printf("mqtt: broker %s:%d\n", host.c_str(), settings::mqttPort());
}

void HomeAssistant_Tick()
{
  if (!inbox) inbox = xQueueCreate(8, sizeof(Inbox));
  String key = settings::mqttHost() + "|" + settings::mqttPort() + "|" + settings::mqttUser() + "|" + settings::mqttPass();
  if (key != conf_key) {  // new broker settings: start over
    stopClient();
    conf_key = key;
    retry_ms = 0;
    n_last = 0;
  }
  if (!settings::mqttHost().length()) {
    setStatus("off");
    return;
  }
  if (!client) {
    if (!Net_Connected()) {
      setStatus("waiting for Wi-Fi");
      return;
    }
    if (retry_ms && millis() - retry_ms < RETRY_MS) return;
    retry_ms = millis() | 1;
    setStatus("connecting");
    startClient();
    return;
  }

  if (!connected) {
    if (refused == 4 || refused == 5) setStatus("broker refused the user or password");
    else if (refused) setStatus("broker refused the connection");
    else setStatus("connecting");
    return;
  }
  setStatus("connected");
  handleInbox();
  uint32_t now = millis();
  if (settings::version() != settings_ver) {  // stations or hidden pages may have changed: new select options
    settings_ver = settings::version();
    announce_due = true;
  }
  if (announce_due) {
    announce_due = false;
    publish(base + "/status", "online");
    announceAll();
    publishStates(true);
    poll_ms = full_ms = now;
    return;
  }
  if (poll_now || now - poll_ms >= STATE_POLL_MS) {
    poll_now = false;
    poll_ms = now;
    bool full = now - full_ms >= FULL_STATE_MS;
    if (full) full_ms = now;
    publishStates(full);
  }
}

const char *HomeAssistant_Status() { return status_text; }

#endif
