#pragma once

#include <Print.h>
#include <stdint.h>

// WiFi link TEST BUILD (LINK_OVER_WIFI in node_config.h): a UDP pipe that
// carries the IR link's frames between the two nodes instead of the IR beam.
// Each datagram is the sender's IPv4 address (4 bytes) followed by one frame's
// bytes exactly as they would go on the IR wire (7 data bits + even parity in
// bit 7); fso_link.cpp still does all the framing, parity, CRC, acks and baud
// negotiation. The host node (WIFI_LINK_HOST_ID) replies to the address in the
// last datagram; the node that joined the host's network sends to the host
// (its gateway).
namespace WifiLink
{
	/** @brief  Call every loop(). Opens the UDP socket once WiFi is up, closes
	 *          it when WiFi drops, and loads the next datagram once the
	 *          previous one has been read. Never blocks. */
	void update();

	/** @brief  Next received byte, or -1 if none is waiting. */
	int read();

	/** @brief  Sends one frame as one datagram. False (and counted as
	 *          dropped) if WiFi is down or the peer is not known yet. */
	bool send(const uint8_t *bytes, uint8_t length);

	void printStatus(Print &out);
}
