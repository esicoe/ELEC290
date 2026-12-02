#include "console.h"

#include <Arduino.h>
#include <stdlib.h>
#include <string.h>

#include "fso_link.h"
#include "ir_sim.h"
#include "message_store.h"
#include "node_config.h"
#include "wifi_hotspot.h"

namespace
{
	const uint8_t LINE_SIZE = 128;					// "tx " + Messages::TEXT_MAX (120) + slack
	const uint32_t HELLO_WAIT_MS = 2000;			// the other module says hello every second
	const uint32_t TX_GIVE_UP_MS = 30000;			// 5 attempts at 1200 baud take about 16 s
	const uint32_t BAUD_WAIT_MS = 20000;			// each rate step is a request, accept and switch

	char line[LINE_SIZE];
	uint8_t length = 0;
	bool lastWasCr = false;	// swallow the LF of a CRLF pair
	bool inCommand = true;	// start-up output counts as a command's output
	bool atLineStart = true;
	void (*service)() = nullptr;

	void prompt()
	{
		Serial.print(F("\r\ncmd> "));
		Serial.write((const uint8_t *)line, length);
	}

	// Prefixes every line with "out> ". While idle (an event, not a command's
	// output), it first leaves the prompt line and afterwards re-shows it.
	class OutPrint : public Print
	{
	public:
		size_t write(uint8_t c) override
		{
			if (c == '\r')
			{
				return 1;
			}
			if (atLineStart)
			{
				if (!inCommand)
				{
					Serial.print(F("\r\n"));
				}
				Serial.print(F("out> "));
				atLineStart = false;
			}
			if (c == '\n')
			{
				Serial.print(F("\r\n"));
				atLineStart = true;
				if (!inCommand)
				{
					prompt();
				}
				return 1;
			}
			return Serial.write(c);
		}
		using Print::write;
	};

	OutPrint outPrint;

	/* ----------------------------------------------------------------------- */
	/* Commands                                                                */
	/* ----------------------------------------------------------------------- */

	void help()
	{
		outPrint.println(F("handshake -> Initiates handshake between systems (T/F)"));
		outPrint.println(F("tx [data.....] -> Transmits data (T/F based on reply)"));
		outPrint.println(F("baud [data...] -> Updates the free space baud communication speed (9600 -> 2400)"));
		outPrint.println(F("status -> IR link and WiFi hotspot state"));
		outPrint.println(F("rx -> Checks the IR receiver for 250 ms"));
		outPrint.println(F("test [baud] -> 256-byte page, 5 trials per baud: success rate"));
		outPrint.println(F("sim <cm> night|indoor|day / sim off -> SIMULATED IR errors (WiFi build)"));
	}

	// Every test result line carries this while the IR model is on.
	void simTag()
	{
#if LINK_OVER_WIFI
		if (IrSim::active())
		{
			outPrint.print(F("[SIMULATED] "));
		}
#endif
	}

	void simUsage()
	{
		outPrint.println(F("F (sim <0.5-200 cm> night|indoor|day, sim off, or sim)"));
	}

	void sim(const char *arg)
	{
#if LINK_OVER_WIFI
		if (*arg == '\0')
		{
			IrSim::printStatus(outPrint);
			return;
		}
		if (strcmp(arg, "off") == 0)
		{
			IrSim::off();
			IrSim::printStatus(outPrint);
			outPrint.println(F("T"));
			return;
		}
		// Distance: whole cm with an optional tenth (8 or 8.5), optional "cm"
		char *end = nullptr;
		uint32_t tenths = strtoul(arg, &end, 10) * 10;
		bool ok = end != arg;
		if (ok && *end == '.' && end[1] >= '0' && end[1] <= '9')
		{
			tenths += (uint32_t)(end[1] - '0');
			end += 2;
		}
		ok = ok && tenths >= 5 && tenths <= 2000;
		while (*end == ' ')
		{
			end++;
		}
		if (strncmp(end, "cm", 2) == 0)
		{
			end += 2;
			while (*end == ' ')
			{
				end++;
			}
		}
		IrSim::Light light = IrSim::Light::Night;
		if (strcmp(end, "indoor") == 0)
		{
			light = IrSim::Light::Indoor;
		}
		else if (strcmp(end, "day") == 0)
		{
			light = IrSim::Light::Day;
		}
		else if (strcmp(end, "night") != 0)
		{
			ok = false;
		}
		if (!ok)
		{
			simUsage();
			return;
		}
		IrSim::set((uint16_t)tenths, light);
		IrSim::printStatus(outPrint);
		outPrint.println(F("T"));
#else
		(void)arg;
		outPrint.println(F("F (the IR simulation runs on the WiFi test build: set LINK_OVER_WIFI 1 and reflash)"));
#endif
	}

	void txOffFail()
	{
		outPrint.println(F("F (transmitter off: D1 is shorted to 5 V, see status)"));
	}

	void handshake()
	{
		if (Link::txOff())
		{
			txOffFail();
			return;
		}
		const uint32_t before = Link::heardCount();
		const uint32_t window = HELLO_WAIT_MS + Link::replyWindowMs();
		const uint32_t start = millis();
		Link::sayHello();
		while (millis() - start < window)
		{
			service();
			if (Link::heardCount() != before)
			{
				outPrint.print(F("heard "));
				outPrint.print(Link::peerName());
				outPrint.print(F(" at "));
				outPrint.print(Link::baud());
				outPrint.println(F(" baud"));
				outPrint.println(F("T"));
				return;
			}
		}
		outPrint.println(F("F (no reply)"));
	}

	void printParity(const Link::TxFrame &f)
	{
		outPrint.print(F("parity: frame of "));
		outPrint.print(f.chars);
		outPrint.print(F(" chars, even parity in bit 7 of each, "));
		outPrint.print(f.parityOnes);
		outPrint.println(F(" parity bits set"));
	}

	void tx(const char *text)
	{
		const uint16_t textLength = (uint16_t)strlen(text);
		if (!Messages::isValidText(text, textLength))
		{
			outPrint.println(F("F (data must be 1-120 printable characters)"));
			return;
		}
		if (Link::txOff())
		{
			txOffFail();
			return;
		}
		const uint32_t parityBefore = Link::parityErrors();
		const uint16_t id = Link::send(text, textLength);
		if (id == 0)
		{
			outPrint.println(F("F (send queue full, try again)"));
			return;
		}

		Link::TxFrame frame = {};
		bool parityShown = false;
		const uint32_t start = millis();
		while (millis() - start < TX_GIVE_UP_MS)
		{
			service();
			if (!parityShown && Link::lastFrame(id, frame))
			{
				printParity(frame); // computed when the frame first went out
				parityShown = true;
			}
			const Messages::Entry *e = Messages::find(id);
			if (e == nullptr)
			{
				outPrint.println(F("F (message dropped from the store)"));
				return;
			}
			if (e->state == Messages::State::Delivered)
			{
				Link::lastFrame(id, frame);
				outPrint.print(F("readback: "));
				outPrint.print(Link::peerName());
				outPrint.print(F(" acknowledged it after "));
				outPrint.print(frame.attempts);
				outPrint.println(frame.attempts == 1 ? F(" try (its parity and CRC checks passed)")
													 : F(" tries (its parity and CRC checks passed)"));
				outPrint.println(F("T"));
				return;
			}
			if (e->state == Messages::State::Failed)
			{
				Link::lastFrame(id, frame);
				outPrint.print(F("readback: no acknowledgement after "));
				outPrint.print(frame.attempts);
				outPrint.print(F(" tries; parity errors received here meanwhile: "));
				outPrint.println(Link::parityErrors() - parityBefore);
				outPrint.println(F("F (no acknowledgement)"));
				return;
			}
		}
		outPrint.println(F("F (no result after 30 s)"));
	}

	void baud(const char *arg)
	{
		char *end = nullptr;
		const unsigned long requested = strtoul(arg, &end, 10);
		while (end != nullptr && *end == ' ')
		{
			end++;
		}
		const uint32_t old = Link::baud();
		if (end == arg || end == nullptr || *end != '\0' || !Link::setMaxBaud(requested))
		{
			outPrint.println(F("F (baud must be 1200, 2400, 4800 or 9600)"));
			return;
		}
		if (old == requested)
		{
			outPrint.print(old);
			outPrint.print(F(" -> "));
			outPrint.println(requested);
			return;
		}
		if (!Link::isUp())
		{
			outPrint.print(F("F (no link; capped at "));
			outPrint.print(requested);
			outPrint.println(F(", applies once the other module answers)"));
			return;
		}
		const uint32_t start = millis();
		while (millis() - start < BAUD_WAIT_MS)
		{
			service();
			if (Link::baud() == requested && Link::isUp())
			{
				outPrint.print(old);
				outPrint.print(F(" -> "));
				outPrint.println(requested);
				return;
			}
		}
		outPrint.print(F("F (still "));
		outPrint.print(Link::baud());
		outPrint.print(F(" baud; capped at "));
		outPrint.print(requested);
		outPrint.println(F(", the link did not get there)"));
	}

	/* ----------------------------------------------------------------------- */
	/* test: success rate of a 256-byte page, 5 trials per baud                */
	/* ----------------------------------------------------------------------- */

	const uint16_t PAGE_SIZE = 256;
	const uint8_t PACKET_MAX = Messages::TEXT_MAX; // 120: a page is 120 + 120 + 16
	const uint8_t TRIALS = 5;
	const uint32_t TEST_BAUDS[] = {9600, 4800, 2400, 1200};

	// Page byte i: the 95 printable characters in turn, so every bit pattern
	// and both parity values go over the link.
	char pageChar(uint16_t i) { return (char)(' ' + i % 95); }

	/** Sends one packet and waits until it is delivered or fails (the link
	 *  retransmits up to 5 times). Returns true if delivered; `attempts` gets
	 *  the number of transmissions. */
	bool deliver(const char *text, uint8_t length, uint8_t &attempts)
	{
		attempts = 0;
		const uint16_t id = Link::send(text, length);
		if (id == 0)
		{
			return false;
		}
		const uint32_t start = millis();
		while (millis() - start < TX_GIVE_UP_MS)
		{
			service();
			const Messages::Entry *e = Messages::find(id);
			if (e == nullptr)
			{
				return false;
			}
			if (e->state == Messages::State::Delivered || e->state == Messages::State::Failed)
			{
				Link::TxFrame frame = {};
				if (Link::lastFrame(id, frame))
				{
					attempts = frame.attempts;
				}
				return e->state == Messages::State::Delivered;
			}
		}
		return false;
	}

	/** Caps the link at `b` (as the baud command does) and waits for it. */
	bool reachBaud(uint32_t b)
	{
		Link::setMaxBaud(b);
		const uint32_t start = millis();
		while (millis() - start < BAUD_WAIT_MS)
		{
			if (Link::baud() == b && Link::isUp())
			{
				return true;
			}
			service();
		}
		return false;
	}

	void printPct(uint16_t part, uint16_t whole)
	{
		outPrint.print(part);
		outPrint.print('/');
		outPrint.print(whole);
		outPrint.print(F(" = "));
		outPrint.print(whole ? (uint32_t)part * 100 / whole : 0);
		outPrint.print('%');
	}

	/** 5 trials at one baud; returns the pages delivered. Each trial first
	 *  brings the link to `b`, and counts only if the link stayed at `b` for
	 *  the whole page: the link's automatic fallback to a lower rate must not
	 *  pass a slower rate's result off as this one's. */
	int8_t testAt(uint32_t b)
	{
		uint8_t pagesOk = 0;
		uint16_t packets = 0, firstTry = 0, retransmissions = 0;
		uint32_t okMs = 0;
		bool linkGone = false; // no link at all: fail the rest without waiting
		for (uint8_t trial = 1; trial <= TRIALS; trial++)
		{
			const bool atRate = !linkGone && reachBaud(b);
			linkGone = linkGone || !Link::isUp();
			const uint16_t switchesBefore = Link::rateSwitchCount();
			const uint32_t parityBefore = Link::parityErrors();
			const uint16_t badBefore = Link::rxBad();
			const uint32_t t0 = millis();
			bool ok = atRate;
			uint8_t sent = 0, firstHere = 0, txHere = 0;
			for (uint16_t at = 0; at < PAGE_SIZE && ok; at += PACKET_MAX)
			{
				const uint8_t n = (uint8_t)min((uint16_t)PACKET_MAX, (uint16_t)(PAGE_SIZE - at));
				char text[PACKET_MAX + 1];
				for (uint8_t i = 0; i < n; i++)
				{
					text[i] = pageChar(at + i);
				}
				text[n] = '\0';
				uint8_t attempts = 0;
				ok = deliver(text, n, attempts);
				sent++;
				txHere += attempts;
				retransmissions += attempts > 1 ? attempts - 1 : 0;
				firstHere += (ok && attempts == 1) ? 1 : 0;
			}
			const uint32_t ms = millis() - t0;
			const bool stayed = Link::rateSwitchCount() == switchesBefore && Link::baud() == b;
			const bool delivered = ok;
			ok = ok && stayed;
			packets += sent;
			firstTry += firstHere;
			if (ok)
			{
				pagesOk++;
				okMs += ms;
			}
			simTag();
			outPrint.print(b);
			outPrint.print(F(" baud, trial "));
			outPrint.print(trial);
			if (ok)
			{
				outPrint.print(F(": page OK, "));
			}
			else if (!atRate)
			{
				outPrint.print(linkGone ? F(": page FAILED (no link), ") : F(": page FAILED (could not get the link to this baud), "));
			}
			else if (delivered)
			{
				outPrint.print(F(": page FAILED (link left this baud, now "));
				outPrint.print(Link::baud());
				outPrint.print(F("), "));
			}
			else
			{
				outPrint.print(F(": page FAILED, "));
			}
			outPrint.print(firstHere);
			outPrint.print('/');
			outPrint.print(sent);
			outPrint.print(F(" packets first try, "));
			outPrint.print(txHere);
			outPrint.print(F(" transmissions, parity errors "));
			outPrint.print(Link::parityErrors() - parityBefore);
			outPrint.print(F(", bad frames "));
			outPrint.print((uint16_t)(Link::rxBad() - badBefore));
			outPrint.print(F(", "));
			outPrint.print(ms);
			outPrint.println(F(" ms"));
		}
		simTag();
		outPrint.print(b);
		outPrint.print(F(" baud SUMMARY: pages delivered "));
		printPct(pagesOk, TRIALS);
		outPrint.print(F(", packets first try "));
		printPct(firstTry, packets);
		outPrint.print(F(", retransmissions "));
		outPrint.print(retransmissions);
		outPrint.print(F(", avg "));
		if (pagesOk)
		{
			const uint32_t avg = okMs / pagesOk;
			outPrint.print(avg);
			outPrint.print(F(" ms/page = "));
			outPrint.print(avg ? (uint32_t)PAGE_SIZE * 1000 / avg : 0);
			outPrint.println(F(" B/s"));
		}
		else
		{
			outPrint.println(F("- (no page delivered)"));
		}
		return (int8_t)pagesOk;
	}

	void test(const char *arg)
	{
		if (Link::txOff())
		{
			txOffFail();
			return;
		}
		uint32_t only = 0;
		if (*arg != '\0')
		{
			char *end = nullptr;
			only = strtoul(arg, &end, 10);
			bool known = false;
			for (uint32_t b : TEST_BAUDS)
			{
				known = known || b == only;
			}
			if (end == arg || *end != '\0' || !known)
			{
				outPrint.println(F("F (baud must be 1200, 2400, 4800 or 9600)"));
				return;
			}
		}
		const uint32_t maxBefore = Link::maxBaud();
		outPrint.println(F("test: 256-byte page = 3 packets (120+120+16), 5 trials/baud; OK = all acked"));
#if LINK_OVER_WIFI
		if (IrSim::active())
		{
			outPrint.print(F("[SIMULATED] "));
			IrSim::printLabel(outPrint);
		}
		else
		{
			outPrint.println(F("link: WiFi, no simulated IR errors"));
		}
#endif
		uint8_t delivered = 0, trials = 0;
		for (uint32_t b : TEST_BAUDS)
		{
			if (only != 0 && b != only)
			{
				continue;
			}
			const int8_t ok = testAt(b);
			trials += TRIALS;
			delivered += ok > 0 ? (uint8_t)ok : 0;
		}
		Link::setMaxBaud(maxBefore); // leave the link as the test found it
		simTag();
		outPrint.print(F("overall: pages delivered "));
		printPct(delivered, trials);
		outPrint.println();
		outPrint.println(delivered == trials ? F("T") : F("F (some pages were not delivered)"));
	}

	/** Argument text if `cmd` matches the first word, else nullptr. */
	const char *match(const char *text, const char *cmd)
	{
		const size_t n = strlen(cmd);
		if (strncmp(text, cmd, n) != 0 || (text[n] != '\0' && text[n] != ' '))
		{
			return nullptr;
		}
		const char *arg = text + n;
		while (*arg == ' ')
		{
			arg++;
		}
		return arg;
	}

	void run(const char *text)
	{
		while (*text == ' ')
		{
			text++;
		}
		const char *arg;
		if ((arg = match(text, "help")) != nullptr)
		{
			help();
		}
		else if ((arg = match(text, "handshake")) != nullptr)
		{
			handshake();
		}
		else if ((arg = match(text, "tx")) != nullptr)
		{
			tx(arg);
		}
		else if ((arg = match(text, "baud")) != nullptr)
		{
			baud(arg);
		}
		else if ((arg = match(text, "status")) != nullptr)
		{
			Hotspot::printStatus(outPrint);
			Link::printStatus(outPrint);
		}
		else if ((arg = match(text, "rx")) != nullptr)
		{
			Link::printReceiver(outPrint);
		}
		else if ((arg = match(text, "test")) != nullptr)
		{
			test(arg);
		}
		else if ((arg = match(text, "sim")) != nullptr)
		{
			sim(arg);
		}
		else
		{
			outPrint.println(F("unknown command (try help)"));
		}
	}
}

namespace Console
{
	Print &out = outPrint;

	void begin()
	{
		inCommand = true;
		atLineStart = true;
		Serial.print(F("\r\n= Console =\r\n"));
	}

	void ready()
	{
		inCommand = false;
		prompt();
	}

	void update(void (*serviceFn)())
	{
		service = serviceFn;
		while (Serial.available())
		{
			const char c = (char)Serial.read();
			if (c == '\n' && lastWasCr)
			{
				lastWasCr = false;
				continue;
			}
			lastWasCr = c == '\r';

			if (c == '\r' || c == '\n')
			{
				Serial.print(F("\r\n"));
				if (length > 0)
				{
					line[length] = '\0';
					inCommand = true;
					run(line);
					inCommand = false;
					length = 0;
				}
				prompt();
				return; // one command per call; the rest waits for the next loop()
			}
			if (c == '\b' || c == 0x7F)
			{
				if (length > 0)
				{
					length--;
					Serial.print(F("\b \b"));
				}
				continue;
			}
			if (c < 0x20 || c > 0x7E)
			{
				continue;
			}
			if (length < LINE_SIZE - 1)
			{
				line[length++] = c;
				Serial.write(c);
			}
		}
	}
}
