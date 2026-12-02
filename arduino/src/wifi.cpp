#include "wifi_hotspot.h"

#include <Arduino.h>
#include <WiFiNINA.h>
#include <utility/wifi_drv.h>

#include "console.h"		 // event messages go through the console's out> lines
#include "node_config.h" // WIFI_SSID comes from NODE_ID

namespace
{

	static_assert(sizeof(WIFI_SSID) - 1 <= WL_SSID_MAX_LENGTH, "SSID too long");
	static_assert(sizeof(WIFI_PASSPHRASE) - 1 <= WL_WPA_KEY_MAX_LENGTH,
								"WPA2 passphrase too long");

	const uint32_t POLL_INTERVAL_MS = 250;
	const uint32_t START_TIMEOUT_MS = 10000;
	const uint32_t JOIN_TIMEOUT_MS = 15000; // joining (WiFi link test build) takes longer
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
		// WiFi link test build, non-host node: join the host's network instead
		// of starting our own. Non-blocking (WiFi.begin() would wait up to 10 s).
		const int8_t result = WIFI_LINK_HOST
								  ? WiFiDrv::wifiSetApPassphrase(
										WIFI_SSID, sizeof(WIFI_SSID) - 1, WIFI_PASSPHRASE,
										sizeof(WIFI_PASSPHRASE) - 1, WIFI_CHANNEL)
								  : WiFiDrv::wifiSetPassphrase(
										WIFI_JOIN_SSID, sizeof(WIFI_JOIN_SSID) - 1, WIFI_PASSPHRASE,
										sizeof(WIFI_PASSPHRASE) - 1);
		enter(result == WL_FAILURE ? State::Failed : State::Starting);
	}

	void fail()
	{
		Console::out.println(WIFI_LINK_HOST ? F("Hotspot failed, will retry")
											: F("WiFi join failed or lost, retrying"));
		enter(State::Failed);
	}

	void printJoined(Print &out)
	{
		out.print(F("WiFi joined \""));
		out.print(WIFI_JOIN_SSID);
		out.print(F("\" as "));
		out.print(WiFi.localIP());
		out.print(F(", web page at http://"));
		out.println(WiFi.localIP());
	}

} // namespace

namespace Hotspot
{

	void begin()
	{
		WiFiDrv::wifiDriverInit();
		const char *firmware = WiFi.firmwareVersion();
		Console::out.print(F("WiFi module firmware "));
		Console::out.print(firmware);
		if (strcmp(firmware, WIFI_FIRMWARE_LATEST_VERSION) < 0)
		{
			Console::out.print(F(" - older than " WIFI_FIRMWARE_LATEST_VERSION
										 ", update it if the hotspot does not appear"));
		}
		Console::out.println();
		start();
	}

	void printStatus(Print &out)
	{
		out.print(F("WiFi \""));
		out.print(WIFI_LINK_HOST ? WIFI_SSID : WIFI_JOIN_SSID);
		out.print(WIFI_LINK_HOST ? F("\": ") : F("\" (joined, WiFi link test build): "));
		out.print(state == State::Up ? F("up") : state == State::Starting ? F("starting") : F("failed"));
		if (!WIFI_LINK_HOST && state == State::Up)
		{
			out.print(F(" as "));
			out.print(WiFi.localIP());
		}
		out.print(F(", module status "));
		out.print(WiFi.status());
		out.print(WIFI_LINK_HOST ? F(" (7 = AP listening, 8 = AP with clients), ")
								 : F(" (3 = connected), "));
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
		const bool running = WIFI_LINK_HOST ? status == WL_AP_LISTENING || status == WL_AP_CONNECTED
											: status == WL_CONNECTED;

		if (state == State::Starting)
		{
			if (running)
			{
				enter(State::Up);
				if (WIFI_LINK_HOST)
				{
					Console::out.print(F("Hotspot \""));
					Console::out.print(WIFI_SSID);
					Console::out.println(F("\" up at http://192.168.4.1"));
				}
				else
				{
					printJoined(Console::out);
				}
			}
			else if (status == (WIFI_LINK_HOST ? WL_AP_FAILED : WL_CONNECT_FAILED) ||
					 now - stateSince >= (WIFI_LINK_HOST ? START_TIMEOUT_MS : JOIN_TIMEOUT_MS))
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
