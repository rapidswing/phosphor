#pragma once

// Home Assistant over MQTT, with MQTT discovery: once a broker is set in the settings (mqtt_host, mqtt_port, mqtt_user,
// mqtt_pass), the board appears in Home Assistant as a device with entities for the noise page, the radio, the volume,
// the page on screen, the display, the alarm and the theme, and keeps their state up to date.
//
// Topics, with <name> the device name (phosphor-1a2b):
//   phosphor/<name>/status                  online | offline (retained, offline is the last will)
//   phosphor/<name>/<entity>/state          retained state of each entity
//   phosphor/<name>/<entity>/set            commands; they go through Gadget_Command, the same path as HTTP /cmd
//   homeassistant/<component>/<name>/<entity>/config   discovery, sent again when Home Assistant comes back online
//
// The MQTT client is ESP-IDF's (esp-mqtt): it runs on its own task and reconnects by itself. Commands are handed to the
// main loop through a queue, so everything they touch is only touched from the loop.

#include <Arduino.h>

void HomeAssistant_Tick();           // main loop: (re)connects when the settings change, runs commands, publishes state
const char *HomeAssistant_Status();  // "off", "connecting", "connected", or why it is not connected (for /status)
