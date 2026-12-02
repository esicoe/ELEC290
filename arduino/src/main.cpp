#include <Arduino.h>

#include "console.h"
#include "fso_link.h"
#include "node_config.h"
#include "web_server.h"
#include "wifi_hotspot.h"

// USB serial console, 250000 baud, any line ending: see include/console.h.
// Type "help" for the commands (handshake, tx, baud, status, rx).

// Everything that must keep running, also while a console command waits.
static void service()
{
	Hotspot::update();
	Link::update();
	WebServer::update();
	Link::update(); // twice per loop: the WiFi calls can take a few ms each
}

void setup()
{
	Serial.begin(250000); // exact on the USB bridge; 115200 is not (console.h)
	Console::begin();
	Console::out.print(F("Optical module "));
	Console::out.print(NODE_NAME);
	Console::out.println(F(" - type help for commands"));
	Hotspot::begin();
	Link::begin();
	WebServer::begin();
	Console::ready();
}

void loop()
{
	service();
	Console::update(service);
}
