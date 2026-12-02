#include "wifi_link.h"

#include "node_config.h"

#if LINK_OVER_WIFI // the IR build does not use this file

#include <Arduino.h>
#include <WiFiNINA.h>
#include <utility/WiFiSocketBuffer.h>
#include <utility/server_drv.h>

#include "wifi_hotspot.h"

// The UDP socket is driven through WiFiNINA's driver calls directly, the same
// calls WiFiUDP makes (WiFiUdp.cpp, 2.1.1), as server.cpp does for TCP:
// WiFiUDP's virtual functions (hostname lookup, multicast, ...) would cost
// about 1 KB of flash that the board does not have.

namespace
{

	// Datagram: the sender's IPv4 address (4 bytes, so the host knows where to
	// reply without WiFiNINA's private remote-address call), then the frame.
	const uint8_t HEADER = 4;
	const uint8_t FRAME_MAX_BYTES = 160; // fso_link.cpp's FRAME_MAX
	const uint8_t DATAGRAM_MAX = HEADER + FRAME_MAX_BYTES;
	const uint8_t HOST_FALLBACK[4] = {192, 168, 4, 1}; // the hotspot's own address

	uint8_t sock = NO_SOCKET_AVAIL;
	uint16_t unread = 0; // bytes of the current datagram still in the module
	bool open = false;
	IPAddress peer;
	bool peerKnown = false; // joiner: from the start; host: once the joiner has spoken
	uint8_t me[4] = {0};		// our own address, sent in every datagram

	uint8_t rxBuf[DATAGRAM_MAX];
	uint8_t rxLength = 0;
	uint8_t rxPos = 0;

	uint32_t datagramsIn = 0;
	uint32_t datagramsOut = 0;
	uint32_t dropped = 0;	// frames not sent: WiFi down, no peer yet, or send error
	uint32_t oversized = 0; // received datagrams that cannot be ours (size), discarded
	uint32_t bytesIn = 0;

	/** Reads up to `length` bytes of the current datagram. One read returns at
	 *  most WiFiNINA's socket buffer (64 bytes on AVR), so this loops. */
	uint8_t readDatagram(uint8_t *into, uint8_t length)
	{
		uint8_t got = 0;
		while (unread > 0 && got < length)
		{
			const int n = WiFiSocketBuffer.read(sock, into + got, length - got);
			if (n <= 0)
			{
				unread = 0; // the module has nothing more for us
				break;
			}
			got += (uint8_t)n;
			unread -= (uint16_t)n;
		}
		return got;
	}

	void close()
	{
		ServerDrv::stopClient(sock);
		WiFiSocketBuffer.close(sock);
		sock = NO_SOCKET_AVAIL;
		unread = 0;
		open = false;
		rxLength = rxPos = 0;
		if (WIFI_LINK_HOST)
		{
			peerKnown = false; // the joiner may come back with another address
		}
	}

} // namespace

namespace WifiLink
{

	void update()
	{
		if (!Hotspot::isUp())
		{
			if (open)
			{
				close();
			}
			return;
		}
		if (!open)
		{
			sock = ServerDrv::getSocket();
			if (sock == NO_SOCKET_AVAIL)
			{
				return; // no socket free; try again next loop
			}
			ServerDrv::startServer(LINK_UDP_PORT, sock, UDP_MODE);
			unread = 0;
			open = true;
			const IPAddress local = WiFi.localIP();
			for (uint8_t i = 0; i < 4; i++)
			{
				me[i] = local[i];
			}
			if (!WIFI_LINK_HOST)
			{
				const IPAddress gateway = WiFi.gatewayIP();
				peer = gateway == IPAddress(0, 0, 0, 0) ? IPAddress(HOST_FALLBACK) : gateway;
				peerKnown = true;
			}
		}
		if (rxPos < rxLength)
		{
			return; // the link layer has not read the last datagram yet
		}
		while (unread > 0) // drop what is left of an oversized datagram
		{
			if (readDatagram(rxBuf, DATAGRAM_MAX) == 0)
			{
				break;
			}
		}
		unread = ServerDrv::availData(sock);
		if (unread == 0)
		{
			return;
		}
		if (unread > DATAGRAM_MAX || unread <= HEADER)
		{
			oversized++;
			return; // not one of ours; discarded on the next call
		}
		const uint8_t got = readDatagram(rxBuf, DATAGRAM_MAX);
		if (got <= HEADER)
		{
			return;
		}
		rxLength = got;
		rxPos = HEADER; // the link layer reads the frame after the address
		datagramsIn++;
		bytesIn += got - HEADER;
		if (WIFI_LINK_HOST)
		{
			peer = IPAddress(rxBuf[0], rxBuf[1], rxBuf[2], rxBuf[3]); // reply to whoever spoke last
			peerKnown = true;
		}
	}

	int read() { return rxPos < rxLength ? rxBuf[rxPos++] : -1; }

	bool send(const uint8_t *bytes, uint8_t length)
	{
		if (!open || !peerKnown)
		{
			dropped++;
			return false;
		}
		if (length == 0)
		{
			return true; // nothing left of the frame (simulated beam): nothing to send
		}
		ServerDrv::startClient((uint32_t)peer, LINK_UDP_PORT, sock, UDP_MODE);
		ServerDrv::insertDataBuf(sock, me, HEADER);
		ServerDrv::insertDataBuf(sock, bytes, length);
		if (!ServerDrv::sendUdpData(sock))
		{
			dropped++;
			return false;
		}
		datagramsOut++;
		return true;
	}

	void printStatus(Print &out)
	{
		out.print(F("WiFi UDP link (test build): "));
		out.print(WIFI_LINK_HOST ? F("host") : F("joined"));
		out.print(F(", port "));
		out.print(LINK_UDP_PORT);
		out.print(F(", peer "));
		if (peerKnown)
		{
			out.print(peer);
		}
		else
		{
			out.print(F("not heard yet"));
		}
		if (!open)
		{
			out.print(F(" (socket closed: WiFi not up)"));
		}
		out.print(F(", datagrams in "));
		out.print(datagramsIn);
		out.print(F(" out "));
		out.print(datagramsOut);
		out.print(F(" dropped "));
		out.print(dropped);
		out.print(F(" malformed "));
		out.print(oversized);
		out.print(F(", bytes in "));
		out.println(bytesIn);
	}

} // namespace WifiLink

#endif // LINK_OVER_WIFI
