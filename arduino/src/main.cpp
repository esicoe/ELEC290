#include <Arduino.h>

#include "fso_link.h"
#include "node_config.h"
#include "web_server.h"
#include "wifi_hotspot.h"

// USB serial console, 115200 baud, any line ending:
//   status        link state, rate, error counts
//   baud <rate>   cap the IR rate (1200, 2400, 4800, 9600), e.g. at the best
//                 error-free rate extra/test.ino reported; lasts until reset
namespace Console
{
	const uint8_t LINE_SIZE = 24;
	char line[LINE_SIZE];
	uint8_t length = 0;

	void help()
	{
		Serial.println(F("Commands: status | rx | baud <1200|2400|4800|9600>"));
	}

	void run()
	{
		line[length] = '\0';
		if (strcmp(line, "status") == 0)
		{
			Hotspot::printStatus(Serial);
			Link::printStatus(Serial);
		}
		else if (strcmp(line, "rx") == 0)
		{
			Link::printReceiver(Serial);
		}
		else if (strncmp(line, "baud ", 5) == 0)
		{
			const uint32_t baud = strtoul(line + 5, nullptr, 10);
			if (Link::setMaxBaud(baud))
			{
				Serial.print(F("IR rate capped at "));
				Serial.print(baud);
				Serial.println(F(" baud"));
			}
			else
			{
				help();
			}
		}
		else if (length > 0)
		{
			help();
		}
	}

	void update()
	{
		while (Serial.available())
		{
			const char c = (char)Serial.read();
			if (c == '\r' || c == '\n')
			{
				run();
				length = 0;
			}
			else if (length < LINE_SIZE - 1)
			{
				line[length++] = c;
			}
		}
	}
}

void setup()
{
	Serial.begin(115200);
	Serial.print(F("\nOptical module "));
	Serial.println(NODE_NAME);
	Console::help();
	Hotspot::begin();
	Link::begin();
	WebServer::begin();
}

void loop()
{
	Hotspot::update();
	Link::update();
	WebServer::update();
	Link::update(); // twice per loop: the WiFi calls can take a few ms each
	Console::update();
}
