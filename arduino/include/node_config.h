#pragma once

#include <stdint.h>

// ---------------------------------------------------------------------------
// Per-board identity. Change NODE_ID, then build and flash.
//
//   NODE_ID "01"  ->  WiFi network "OpticalModule01", chat name "Node01"
//   NODE_ID "02"  ->  WiFi network "OpticalModule02", chat name "Node02"
//
// The chat name travels in every IR frame, so the other module shows who sent
// each message. Letters, digits, '-' and '_' only; the chat name ("Node" +
// NODE_ID) can be at most 8 characters, so NODE_ID at most 4.
// The two modules need different IDs: each ignores frames carrying its own
// name (its own beam reflected back), so twins would never link.
// A build flag such as -D NODE_ID=\"02\" in platformio.ini also works.
// ---------------------------------------------------------------------------
#ifndef NODE_ID
#define NODE_ID "02"
#endif

constexpr char NODE_NAME[] = "Node" NODE_ID;
constexpr char WIFI_SSID[] = "OpticalModule" NODE_ID;
constexpr char WIFI_PASSPHRASE[] = "opticalmodule"; // the same on every node
constexpr uint8_t WIFI_CHANNEL = 6;

// ---------------------------------------------------------------------------
// TEST BUILD SWITCH. 1 carries the link over WiFi instead of the IR beam: the
// same frames (parity bit on every byte, CRC, acks, baud negotiation), each
// frame sent as one UDP packet. 0 = the normal IR build.
//
// The WiFi chip cannot host a network and join one at the same time, so in
// the WiFi build the node whose ID is WIFI_LINK_HOST_ID keeps its hotspot and
// the other node joins it instead of starting its own; that node's web page
// is then at its own address on the host's network (printed on its console).
// ---------------------------------------------------------------------------
#ifndef LINK_OVER_WIFI
#define LINK_OVER_WIFI 0
#endif
#define WIFI_LINK_HOST_ID "01"

constexpr bool sameText(const char *a, const char *b)
{
	return *a == *b && (*a == '\0' || sameText(a + 1, b + 1));
}

// True when this node hosts a hotspot (always, in the IR build).
constexpr bool WIFI_LINK_HOST = !LINK_OVER_WIFI || sameText(NODE_ID, WIFI_LINK_HOST_ID);
constexpr char WIFI_JOIN_SSID[] = "OpticalModule" WIFI_LINK_HOST_ID; // what the other node joins
constexpr uint16_t LINK_UDP_PORT = 4210;

constexpr uint8_t NAME_MAX = 8; // longest chat name an IR frame may carry

constexpr bool isNameChar(char c)
{
	return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
		   (c >= '0' && c <= '9') || c == '-' || c == '_';
}

// Recursive: the toolchain builds with C++11 constexpr rules.
constexpr bool namePartValid(const char *name, uint8_t at)
{
	return name[at] == '\0' ? at >= 1 && at <= NAME_MAX
							: at < NAME_MAX && isNameChar(name[at]) && namePartValid(name, at + 1);
}

constexpr bool isValidName(const char *name) { return namePartValid(name, 0); }

static_assert(isValidName(NODE_NAME),
			  "NODE_ID: letters, digits, '-' or '_', at most 4 characters");
static_assert(sizeof(WIFI_SSID) - 1 <= 32, "SSID must be 1-32 characters");
static_assert(sizeof(WIFI_PASSPHRASE) - 1 >= 8 && sizeof(WIFI_PASSPHRASE) - 1 <= 63,
			  "WPA2 passphrase must be 8-63 characters");
