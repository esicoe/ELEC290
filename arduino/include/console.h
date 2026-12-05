#pragma once

#include <Print.h>

// USB serial console, 115200 baud, any line ending:
//
//   = Console =
//   cmd> (typed command)
//   out> (output lines)
//
//   cmd> (next command, after a blank line)
//
// Commands:
//   handshake      says hello; T if the other module is heard back, else F
//   tx <text>      sends a message: shows the frame's parity bits, then whether
//                  the other module acknowledged it (its parity and CRC checks
//                  passed), then T or F
//   baud <rate>    caps the IR rate (1200, 2400, 4800, 9600), waits for the
//                  link to get there and prints "old -> new"
//   status, rx     link and hotspot state; a 250 ms receiver check
namespace Console
{
	/** @brief  Prints the banner. Output until ready() shows as out> lines. */
	void begin();

	/** @brief  Ends the start-up output and shows the first cmd> prompt. */
	void ready();

	/** @brief  Reads USB input and runs a finished command line.
	 *  @param  service  Called while a command waits (WiFi, web, IR link). */
	void update(void (*service)());

	/** @brief  Output for commands and events: every line gets "out> ". An
	 *          event printed while idle re-shows the prompt and any half-typed
	 *          command after it. */
	extern Print &out;
}
