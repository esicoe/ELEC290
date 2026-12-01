#include "wifi_hotspot.h"

#include <Arduino.h>
#include <WiFiNINA.h>
#include <utility/wifi_drv.h>

#include "node_config.h" // WIFI_SSID comes from NODE_ID

namespace
{

	static_assert(sizeof(WIFI_SSID) - 1 <= WL_SSID_MAX_LENGTH, "SSID too long");
	static_assert(sizeof(WIFI_PASSPHRASE) - 1 <= WL_WPA_KEY_MAX_LENGTH,
								"WPA2 passphrase too long");

	const uint32_t POLL_INTERVAL_MS = 250;
	const uint32_t START_TIMEOUT_MS = 10000;
	const uint32_t RETRY_DELAY_MS = 5000;

	enum class State : uint8_t
	{
		Starting,
		Up,
		Failed
	};

	State state = State::Failed;
	uint32_t stateSince = 0;
	uint32_t lastPoll = 0;

	void enter(State next)
	{
		state = next;
		stateSince = millis();
	}

	void start()
	{
		const int8_t result = WiFiDrv::wifiSetApPassphrase(
				WIFI_SSID, sizeof(WIFI_SSID) - 1, WIFI_PASSPHRASE,
				sizeof(WIFI_PASSPHRASE) - 1, WIFI_CHANNEL);
		enter(result == WL_FAILURE ? State::Failed : State::Starting);
	}

	void fail()
	{
		Serial.println(F("Hotspot failed, will retry"));
		enter(State::Failed);
	}

} // namespace

namespace Hotspot
{

	void begin()
	{
		WiFiDrv::wifiDriverInit();
		const char *firmware = WiFi.firmwareVersion();
		Serial.print(F("WiFi module firmware "));
		Serial.print(firmware);
		if (strcmp(firmware, WIFI_FIRMWARE_LATEST_VERSION) < 0)
		{
			Serial.print(F(" - older than " WIFI_FIRMWARE_LATEST_VERSION
										 ", update it if the hotspot does not appear"));
		}
		Serial.println();
		start();
	}

	void printStatus(Print &out)
	{
		out.print(F("WiFi \""));
		out.print(WIFI_SSID);
		out.print(F("\": "));
		out.print(state == State::Up ? F("up") : state == State::Starting ? F("starting") : F("failed"));
		out.print(F(", module status "));
		out.print(WiFi.status());
		out.print(F(" (7 = AP listening, 8 = AP with clients), "));
		out.print(WiFi.firmwareVersion());
		out.println();
	}

	void update()
	{
		const uint32_t now = millis();

		if (state == State::Failed)
		{
			if (now - stateSince >= RETRY_DELAY_MS)
			{
				start();
			}
			return;
		}

		if (now - lastPoll < POLL_INTERVAL_MS)
		{
			return;
		}
		lastPoll = now;

		const uint8_t status = WiFi.status();
		const bool running = status == WL_AP_LISTENING || status == WL_AP_CONNECTED;

		if (state == State::Starting)
		{
			if (running)
			{
				enter(State::Up);
				Serial.print(F("Hotspot \""));
				Serial.print(WIFI_SSID);
				Serial.println(F("\" up at http://192.168.4.1"));
			}
			else if (status == WL_AP_FAILED || now - stateSince >= START_TIMEOUT_MS)
			{
				fail();
			}
		}
		else if (!running)
		{
			fail();
		}
	}

	bool isUp() { return state == State::Up; }

}
