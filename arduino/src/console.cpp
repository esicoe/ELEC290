#include "console.h"

#include <Arduino.h>
#include <stdlib.h>
#include <string.h>

#include "fso_link.h"
#include "message_store.h"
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
	}

	void handshake()
	{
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
