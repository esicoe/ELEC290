#pragma once

#include <Print.h>
#include <stdint.h>

// Free-space optical link to the other module over Serial1: IR LED on D1,
// BPW40 on D0. Same physical layer as extra/test.ino: 8N1 on the wire, 7 data
// bits + an even-parity bit in bit 7. On top of that: framed and CRC-checked
// packets, acknowledgements with retransmission, and automatic rate
// negotiation between 1200 and 9600 baud.
// Test build (LINK_OVER_WIFI in node_config.h): the same frames travel over
// WiFi UDP instead of the IR beam (see wifi_link.h); this interface is unchanged.
namespace Link
{
	void begin();
	void update(); // call every loop(); never blocks

	/** @brief  Queues a message (printable ASCII, 1-120 chars) for the other
	 *          module. Returns its id in the message store, or 0 if the text
	 *          is invalid or the queue is full. */
	uint16_t send(const char *text, uint16_t length);

	bool isUp();				 // heard the other module recently
	const char *peerName(); // "" until the other module is first heard
	uint32_t baud();			 // current rate on the wire
	uint16_t rateSwitchCount(); // rate changes since start-up (wraps)
	uint32_t maxBaud();
	uint16_t rxBad(); // frames dropped for parity, CRC or format errors

	/** @brief  Caps the rate, e.g. at the best rate extra/test.ino found.
	 *          Must be 1200, 2400, 4800 or 9600. Lasts until reset. */
	bool setMaxBaud(uint32_t baud);

	void printStatus(Print &out);

	/** @brief  True if the start-up check found D1 tied to 5 V. The UART
	 *          transmitter then stays off (receive only) so no 0 bit drives
	 *          the pin into the short; frames are dropped instead of sent. */
	bool txOff();

	/* For the console's handshake and tx commands (no change on the wire) */

	/** @brief  Sends a hello as soon as the transmitter is free. */
	void sayHello();

	/** @brief  Valid frames heard from the other module since start-up. */
	uint32_t heardCount();

	/** @brief  How long a reply may take at the current rate, in ms. */
	uint32_t replyWindowMs();

	/** @brief  Bytes received with a parity error since start-up. */
	uint32_t parityErrors();

	/** The last frame sent for a message, with its parity bits counted. */
	struct TxFrame
	{
		uint16_t messageId; // in the message store
		uint8_t chars;		// characters on the wire, STX to ETX
		uint8_t parityOnes; // how many of them carried a 1 in the parity bit
		uint8_t attempts;	// transmissions so far
	};

	/** @brief  The last frame sent for this message; false if none yet. */
	bool lastFrame(uint16_t messageId, TxFrame &out);

	/** @brief  Receiver check: samples D0 for 250 ms and prints raw byte,
	 *          parity and frame counts. Blocks for 250 ms. */
	void printReceiver(Print &out);
}
