#pragma once

#include <Print.h>
#include <stdint.h>

// Free-space optical link to the other module over Serial1: IR LED on D1,
// BPW40 on D0. Same physical layer as extra/test.ino: 8N1 on the wire, 7 data
// bits + an even-parity bit in bit 7. On top of that: framed and CRC-checked
// packets, acknowledgements with retransmission, and automatic rate
// negotiation between 1200 and 9600 baud.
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
	uint32_t maxBaud();
	uint16_t rxBad(); // frames dropped for parity, CRC or format errors

	/** @brief  Caps the rate, e.g. at the best rate extra/test.ino found.
	 *          Must be 1200, 2400, 4800 or 9600. Lasts until reset. */
	bool setMaxBaud(uint32_t baud);

	void printStatus(Print &out);

	/** @brief  Receiver check: samples D0 for 250 ms and prints raw byte,
	 *          parity and frame counts. Blocks for 250 ms. */
	void printReceiver(Print &out);
}
