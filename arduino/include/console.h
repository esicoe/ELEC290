#pragma once

#include <Print.h>

// USB serial console, 250000 baud, any line ending. Not 115200: the board's
// USB bridge (mEDBG) runs that at 111111 baud, 3.5% slow, and on some boards
// every line comes out garbled. 250000 is exact on both chips.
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
//   test [baud]    success rate: a 256-byte page (3 packets) 5 times at each
//                  baud 9600/4800/2400/1200 (or only [baud]); per-trial lines,
//                  a summary per baud, then T if every page was delivered.
//                  A trial counts only if the link stayed at that baud.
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
