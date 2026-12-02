/**
 * IR link layer. See include/fso_link.h for the interface.
 *
 * Frame on the wire (every byte 7-bit ASCII with even parity in bit 7):
 *
 *   STX type US src US seq US payload US crc ETX          (US = 0x1F)
 *
 *   type     H hello, M message, A ack, S rate request, T rate accept
 *   src      sender's chat name (NODE_NAME), 1-8 characters
 *   seq      2 hex digits; for M and A, the message sequence number
 *   payload  H: 2 digits, highest rate index it accepts, current rate index
 *            M: the text, printable ASCII; S and T: 1 digit, the rate index
 *   crc      CRC-8 (poly 0x07) of everything from type to the last US, 2 hex
 *
 * Control characters never appear inside a field, so a receiver always
 * resynchronises on the next STX. Parity rejects most corrupted bytes on its
 * own; the CRC catches what parity misses.
 *
 * Rate negotiation: both modules start at 1200 baud and send a hello every
 * second. Once linked, the module with the alphabetically smaller name (the
 * leader) asks to step up one rate at a time: S(n) -> T(n), then both switch.
 * After a switch each side must hear the other within PROBATION_MS or it goes
 * back to the previous rate, which then becomes the ceiling for a minute.
 * Repeated bad frames or a failed message also lower the ceiling, and either
 * side then asks to step down. If the link is lost, both return to 1200.
 */

#include "fso_link.h"

#include <Arduino.h>
#include <string.h>

#include "console.h"
#include "message_store.h"
#include "node_config.h"
#include "ir_sim.h"		 // LINK_OVER_WIFI test build only: simulated beam
#include "wifi_link.h" // LINK_OVER_WIFI test build only

namespace
{

	/* ----------------------------------------------------------------------- */
	/* Pins and parameters                                                     */
	/* ----------------------------------------------------------------------- */

	// Same pins as extra/test.ino.
	const uint8_t TX_PIN = 1; // D1: Serial1 TX, drives the IR LED (HIGH = on)
	const uint8_t RX_PIN = 0; // D0: Serial1 RX, BPW40 emitter / R6 node

	// test.ino's TEST_BAUDS up to its FIRMWARE_MAX.
	const uint32_t RATES[] = {1200, 2400, 4800, 9600};
	const uint8_t RATE_COUNT = sizeof RATES / sizeof RATES[0];
	const uint8_t BASE_RATE = 0;

#ifdef FSO_LOOPBACK
	// Single-board test: LED aimed at its own BPW40 (extra/test.ino's setup).
	// The module accepts its own frames, so it talks to itself.
	const bool LOOPBACK = true;
#else
	const bool LOOPBACK = false;
#endif

	const char STX = 0x02;
	const char ETX = 0x03;
	const char US = 0x1F;

	const char T_HELLO = 'H';
	const char T_MESSAGE = 'M';
	const char T_ACK = 'A';
	const char T_RATE_REQUEST = 'S';
	const char T_RATE_ACCEPT = 'T';

	// STX type US name US seq(2) US payload US crc(2) ETX
	const uint8_t FRAME_OVERHEAD = 11 + NAME_MAX;
	const uint8_t FRAME_MAX = 160;
	static_assert(FRAME_OVERHEAD + Messages::TEXT_MAX <= FRAME_MAX,
								"a full message must fit in one frame");

	const uint32_t HELLO_INTERVAL_MS = 1000;
	const uint32_t LINK_TIMEOUT_MS = 4000;	 // no frame from the peer for this long = link down
	const uint32_t PROBATION_MS = 3000;			 // must hear the peer this soon after a switch
	const uint32_t SWITCH_SETTLE_MS = 50;		 // let the peer switch before talking
	const uint32_t RAISE_RETRY_MS = 5000;		 // after an unanswered rate request
	const uint32_t CEILING_HOLD_MS = 60000;	 // how long a rate that failed stays off-limits
	const uint32_t ERROR_WINDOW_MS = 5000;
	const uint8_t ERROR_LIMIT = 3;					 // bad frames per window that lower the rate
	const uint32_t DUPLICATE_WINDOW_MS = 30000;
	const uint32_t REPLY_SLACK_MS = 300;
	const uint8_t MAX_ATTEMPTS = 5;
	const uint8_t QUEUE_SIZE = 4;
	const uint8_t ACK_QUEUE_SIZE = 2;

	/* ----------------------------------------------------------------------- */
	/* State                                                                   */
	/* ----------------------------------------------------------------------- */

	// Rate
	uint8_t rate = BASE_RATE;
	uint16_t rateSwitches = 0; // for the console's test: did the rate change mid-trial?
	uint8_t maxRate = RATE_COUNT - 1;
	uint8_t ceiling = RATE_COUNT - 1; // lowered when a rate misbehaves
	uint32_t ceilingSince = 0;

	int8_t requestRate = -1; // our S(n), waiting for T(n)
	bool requestSent = false;
	uint32_t requestDeadline = 0;
	int8_t acceptRate = -1; // T(n) to send, then switch
	int8_t switchRate = -1; // switch as soon as the transmitter is idle
	bool switchProbation = false;
	bool probation = false;
	uint8_t probationFrom = BASE_RATE;
	uint32_t probationEnd = 0;
	uint32_t nextRaise = 0;

	// Peer
	bool linkUp = false;
	uint32_t lastHeard = 0;
	char peer[NAME_MAX + 1] = "";
	uint8_t peerMax = RATE_COUNT - 1;

	// Receiver
	char rxBuf[FRAME_MAX];
	uint8_t rxLength = 0;
	bool rxInFrame = false;
	uint16_t rxGood = 0;
	uint16_t rxBadFrames = 0;
	uint32_t rxBytes = 0;		 // raw bytes from the UART, for the "rx" command
	uint32_t rxParityErrors = 0;
	uint8_t errorCount = 0;
	uint32_t errorWindowStart = 0;
	int16_t lastRxSeq = -1; // for dropping retransmitted duplicates
	uint32_t lastRxAt = 0;

	// Transmitter
	char txBuf[FRAME_MAX];
	uint8_t txLength = 0;
	uint8_t txPos = 0;
	bool txBusy = false;
	char txType = 0;
	uint32_t txStartedAt = 0; // WiFi test build: paces each frame at the current rate
	uint8_t txRate = 0;					// payload of the T frame being sent
	uint16_t txMessageId = 0; // store id of the M frame being sent
	uint32_t nextHello = 0;
	uint8_t ackQueue[ACK_QUEUE_SIZE];
	uint8_t ackCount = 0;

	// Outgoing messages, oldest first; stop-and-wait on the first.
	struct Outgoing
	{
		uint16_t id; // in the message store
		uint8_t seq;
	};
	Outgoing queue[QUEUE_SIZE];
	uint8_t queueCount = 0;
	uint8_t attempts = 0;
	bool awaitingAck = false;
	uint32_t ackDeadline = 0;
	uint8_t nextSeq = 0;
	bool seqSeeded = false;

	// Wiring found by checkPins() at start-up
	bool txShorted = false; // D1 tied to 5 V: the transmitter stays off
#if !LINK_OVER_WIFI
	bool txLoad = false;		// D1 sees the 2N3904 base through R4
	bool rxLoad = false;		// D0 sees R6 to GND
#endif

	// For the console (Link::heardCount, Link::lastFrame)
	uint32_t heardFrames = 0;				  // valid frames from the other module
	Link::TxFrame lastMessageFrame = {0, 0, 0, 0}; // last M frame sent, parity bits counted
	uint8_t lastRxChars = 0;				  // characters of the frame being handled, STX to ETX

	/* ----------------------------------------------------------------------- */
	/* Helpers                                                                 */
	/* ----------------------------------------------------------------------- */

	/** @brief  7-bit char -> 8-bit frame with even parity in bit 7. (test.ino) */
	uint8_t withParity(uint8_t c)
	{
		uint8_t ones = 0;
		c &= 0x7F;
		for (uint8_t v = c; v; v >>= 1)
		{
			ones ^= v & 1;
		}
		return c | (uint8_t)(ones << 7);
	}

	/** @brief  True if all 8 bits have even parity. (test.ino) */
	bool parityOk(uint8_t frame)
	{
		uint8_t ones = 0;
		for (uint8_t v = frame; v; v >>= 1)
		{
			ones ^= v & 1;
		}
		return ones == 0;
	}

	uint8_t crc8(const char *data, uint8_t length)
	{
		uint8_t crc = 0;
		for (uint8_t i = 0; i < length; i++)
		{
			crc ^= (uint8_t)data[i];
			for (uint8_t bit = 0; bit < 8; bit++)
			{
				crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x07) : (uint8_t)(crc << 1);
			}
		}
		return crc;
	}

	char hexDigit(uint8_t v) { return "0123456789ABCDEF"[v & 0x0F]; }

	int16_t parseHex2(const char *s)
	{
		int16_t value = 0;
		for (uint8_t i = 0; i < 2; i++)
		{
			const char c = s[i];
			int8_t digit;
			if (c >= '0' && c <= '9')
				digit = c - '0';
			else if (c >= 'A' && c <= 'F')
				digit = c - 'A' + 10;
			else
				return -1;
			value = (int16_t)(value * 16 + digit);
		}
		return value;
	}

	int8_t parseRate(const char *s, uint8_t length)
	{
		return (length >= 1 && s[0] >= '0' && s[0] < '0' + RATE_COUNT) ? s[0] - '0' : -1;
	}

	// True once `now` has reached `deadline`, across millis() wrap-around.
	bool reached(uint32_t now, uint32_t deadline) { return (int32_t)(now - deadline) >= 0; }

	// Time on the wire for `bytes` at the current rate (10 bits per byte).
	uint32_t frameMs(uint16_t bytes) { return (uint32_t)bytes * 10000UL / RATES[rate] + 1; }

	// The peer may be sending a full frame before it can answer ours.
	uint32_t replyTimeoutMs() { return 2 * frameMs(FRAME_MAX) + REPLY_SLACK_MS; }

	// Highest rate we accept right now.
	uint8_t allowedRate() { return min(maxRate, ceiling); }

	bool isLeader() { return LOOPBACK || strcmp(NODE_NAME, peer) < 0; }

#if !LINK_OVER_WIFI
	// True when the last byte has left the UART's shift register.
	bool uartIdle()
	{
		return !(HWSERIAL1->CTRLA & USART_DREIE_bm) && (HWSERIAL1->STATUS & USART_TXCIF_bm);
	}
#endif

	void logRate(const __FlashStringHelper *what)
	{
		Console::out.print(F("IR: "));
		Console::out.print(what);
		Console::out.print(' ');
		Console::out.print(RATES[rate]);
		Console::out.println(F(" baud"));
	}

	/** @brief  Start-up wiring check, before the UART owns the pins.
	 *          D1 driven LOW must read LOW; if it reads HIGH it is tied to 5 V,
	 *          and every 0 bit would push the pin driver into that short.
	 *          With only the pull-up on, D1 reads LOW when R4 leads into the
	 *          2N3904 base (the junction holds it near 0.7 V), and D0 reads
	 *          LOW when R6 is there (about 1.3 V), unless light on the BPW40
	 *          lifts it. Not used in the WiFi link test build. */
#if !LINK_OVER_WIFI
	void checkPins()
	{
		pinMode(TX_PIN, OUTPUT);
		digitalWrite(TX_PIN, LOW);
		delayMicroseconds(20);
		txShorted = digitalRead(TX_PIN) == HIGH;
		pinMode(TX_PIN, INPUT_PULLUP);
		delayMicroseconds(200);
		txLoad = digitalRead(TX_PIN) == LOW;
		pinMode(TX_PIN, INPUT); // R5 keeps the LED off

		pinMode(RX_PIN, INPUT_PULLUP);
		delayMicroseconds(200);
		rxLoad = digitalRead(RX_PIN) == LOW;
		pinMode(RX_PIN, INPUT);
	}

	void printPins(Print &out)
	{
		out.print(F("IR: D1 (LED driver) "));
		if (txShorted)
			out.println(F("reads HIGH while driven LOW: shorted to 5 V. Transmitter OFF to protect the pin; fix the wiring, then reset"));
		else if (txLoad)
			out.println(F("ok: R4 into the 2N3904 base found"));
		else
			out.println(F("has no load: R4/2N3904 not connected (or no GND to the circuit), the LED will not light"));
		out.print(F("IR: D0 (receiver)   "));
		if (rxLoad)
			out.println(F("ok: R6 to GND found"));
		else
			out.println(F("not pulled to GND: R6/BPW40 not connected (or no GND to the circuit), or light was on the BPW40"));
	}
#endif // !LINK_OVER_WIFI

	/* ----------------------------------------------------------------------- */
	/* UART and rate switching                                                 */
	/* ----------------------------------------------------------------------- */

	void openUart(uint8_t r)
	{
#if LINK_OVER_WIFI
		(void)r; // over WiFi the rate only paces the transmitter (pumpTx)
#else
		Serial1.end();
		Serial1.begin(RATES[r], SERIAL_8N1);
		pinMode(RX_PIN, INPUT); // begin() turns on the RX pull-up; it fights R6
		if (txShorted)
		{
			HWSERIAL1->CTRLB &= ~USART_TXEN_bm; // receive only
			pinMode(TX_PIN, INPUT);
		}
		while (Serial1.available())
		{
			Serial1.read();
		}
#endif
		rxInFrame = false;
		rxLength = 0;
	}

	void lowerCeiling(uint8_t r)
	{
		if (r < ceiling)
		{
			ceiling = r;
		}
		ceilingSince = millis();
	}

	void scheduleSwitch(uint8_t r, bool withProbation)
	{
		switchRate = r;
		switchProbation = withProbation;
	}

	void applySwitch(uint8_t r, bool withProbation)
	{
		const uint8_t from = rate;
		if (r == from)
		{
			return;
		}
		rate = r;
		rateSwitches++;
		openUart(r);

		const uint32_t now = millis();
		lastHeard = now; // the peer gets a fair chance at the new rate
		nextHello = now + SWITCH_SETTLE_MS;
		errorCount = 0;
		errorWindowStart = now;
		probation = withProbation;
		probationFrom = from;
		probationEnd = now + PROBATION_MS;
		if (awaitingAck)
		{
			ackDeadline = now + replyTimeoutMs();
		}
		logRate(withProbation ? F("trying") : F("now at"));
	}

	void request(uint8_t r)
	{
		requestRate = r;
		requestSent = false;
	}

	/* ----------------------------------------------------------------------- */
	/* Transmitter                                                             */
	/* ----------------------------------------------------------------------- */

	void transmit(char type, uint8_t seq, const char *payload, uint8_t length)
	{
		uint8_t n = 0;
		txBuf[n++] = STX;
		txBuf[n++] = type;
		txBuf[n++] = US;
		for (const char *p = NODE_NAME; *p; p++)
		{
			txBuf[n++] = *p;
		}
		txBuf[n++] = US;
		txBuf[n++] = hexDigit(seq >> 4);
		txBuf[n++] = hexDigit(seq);
		txBuf[n++] = US;
		memcpy(txBuf + n, payload, length);
		n += length;
		txBuf[n++] = US;
		const uint8_t crc = crc8(txBuf + 1, n - 1);
		txBuf[n++] = hexDigit(crc >> 4);
		txBuf[n++] = hexDigit(crc);
		txBuf[n++] = ETX;

		txLength = n;
		txPos = 0;
		txType = type;
		txBusy = true;
		txStartedAt = millis();
	}

	void popMessage()
	{
		for (uint8_t i = 1; i < queueCount; i++)
		{
			queue[i - 1] = queue[i];
		}
		queueCount--;
		attempts = 0;
		awaitingAck = false;
	}

	// The frame in txBuf has fully left the UART.
	void frameDone()
	{
		const uint32_t now = millis();
		switch (txType)
		{
		case T_MESSAGE:
			if (queueCount > 0 && queue[0].id == txMessageId)
			{
				Messages::Entry *e = Messages::find(txMessageId);
				if (e != nullptr && e->state == Messages::State::Queued)
				{
					e->state = Messages::State::Sent; // first receipt: it is on air
				}
				awaitingAck = true;
				ackDeadline = now + replyTimeoutMs();
			}
			break;
		case T_RATE_ACCEPT:
			scheduleSwitch(txRate, true);
			break;
		case T_RATE_REQUEST:
			requestDeadline = now + replyTimeoutMs();
			break;
		}
	}

	void pumpTx()
	{
		if (!txBusy)
		{
			return;
		}
		if (txShorted) // nothing goes on the wire; the frame counts as sent
		{
			txBusy = false;
			frameDone();
			return;
		}
#if LINK_OVER_WIFI
		// One datagram per frame: the same bytes the UART would send, released
		// once the frame would have finished at the current rate, so the baud
		// setting still governs speed and the link's timeouts still fit.
		if (millis() - txStartedAt < frameMs(txLength))
		{
			return;
		}
		uint8_t wire[FRAME_MAX];
		uint8_t n = 0;
		for (uint8_t i = 0; i < txLength; i++)
		{
			uint8_t b = withParity((uint8_t)txBuf[i]);
			if (IrSim::passByte(b, RATES[rate])) // simulated beam, if turned on
			{
				wire[n++] = b;
			}
		}
		WifiLink::send(wire, n); // a dropped frame is retried like a lost one
		txBusy = false;
		frameDone();
#else
		if (txPos < txLength)
		{
			int room = Serial1.availableForWrite(); // never block loop()
			while (room-- > 0 && txPos < txLength)
			{
				Serial1.write(withParity((uint8_t)txBuf[txPos++]));
			}
			return;
		}
		if (uartIdle())
		{
			txBusy = false;
			frameDone();
		}
#endif
	}

	void failMessage()
	{
		Messages::Entry *e = Messages::find(queue[0].id);
		if (e != nullptr)
		{
			e->state = Messages::State::Failed;
		}
		Console::out.print(F("IR: message "));
		Console::out.print(queue[0].id);
		Console::out.println(F(" failed, no acknowledgement"));
		popMessage();
		if (linkUp && rate > BASE_RATE)
		{
			lowerCeiling(rate - 1); // tick() then asks to step down
		}
	}

	void sendNextMessage(uint32_t now)
	{
		if (queueCount == 0)
		{
			return;
		}
		if (awaitingAck)
		{
			if (!reached(now, ackDeadline))
			{
				return;
			}
			awaitingAck = false;
			if (attempts >= MAX_ATTEMPTS)
			{
				failMessage();
				return;
			}
		}
		const Messages::Entry *e = Messages::find(queue[0].id);
		if (e == nullptr) // pushed out of the store by newer messages
		{
			popMessage();
			return;
		}
		attempts++;
		txMessageId = queue[0].id;
		transmit(T_MESSAGE, queue[0].seq, e->text, (uint8_t)strlen(e->text));

		// Record the frame for the console: its parity bits are the ones
		// pumpTx() adds with withParity() to each byte.
		uint8_t ones = 0;
		for (uint8_t i = 0; i < txLength; i++)
		{
			ones += (withParity((uint8_t)txBuf[i]) & 0x80) ? 1 : 0;
		}
		lastMessageFrame = {txMessageId, txLength, ones, attempts};
	}

	// Starts the most urgent frame; only called while the transmitter is idle.
	void schedule(uint32_t now)
	{
		if (switchRate >= 0)
		{
			const int8_t r = switchRate;
			switchRate = -1;
			applySwitch((uint8_t)r, switchProbation);
			return;
		}
		if (ackCount > 0)
		{
			const uint8_t seq = ackQueue[0];
			for (uint8_t i = 1; i < ackCount; i++)
			{
				ackQueue[i - 1] = ackQueue[i];
			}
			ackCount--;
			transmit(T_ACK, seq, "", 0);
			return;
		}
		if (acceptRate >= 0)
		{
			const char digit = (char)('0' + acceptRate);
			txRate = (uint8_t)acceptRate;
			acceptRate = -1;
			transmit(T_RATE_ACCEPT, 0, &digit, 1);
			return;
		}
		if (requestRate >= 0 && !requestSent)
		{
			const char digit = (char)('0' + requestRate);
			requestSent = true;
			requestDeadline = now + frameMs(FRAME_MAX) + replyTimeoutMs(); // reset in frameDone()
			transmit(T_RATE_REQUEST, 0, &digit, 1);
			return;
		}
		if (reached(now, nextHello))
		{
			const char payload[2] = {(char)('0' + allowedRate()), (char)('0' + rate)};
			nextHello = now + HELLO_INTERVAL_MS;
			transmit(T_HELLO, 0, payload, 2);
			return;
		}
		sendNextMessage(now);
	}

	/* ----------------------------------------------------------------------- */
	/* Receiver                                                                */
	/* ----------------------------------------------------------------------- */

	void badFrame()
	{
		rxBadFrames++;
		if (!probation) // a switch always garbles a frame or two
		{
			errorCount++;
		}
	}

	void queueAck(uint8_t seq)
	{
		if (ackCount == ACK_QUEUE_SIZE)
		{
			ackCount--; // drop the newest; the sender will retransmit
		}
		ackQueue[ackCount++] = seq;
	}

	void heard(const char *src, uint8_t srcLength, uint32_t now)
	{
		lastHeard = now;
		rxGood++;
		heardFrames++;
		memcpy(peer, src, srcLength);
		peer[srcLength] = '\0';
		if (!linkUp)
		{
			linkUp = true;
			Console::out.print(F("IR: link up with "));
			Console::out.println(peer);
		}
		if (probation)
		{
			probation = false;
			logRate(F("confirmed"));
		}
	}

	void onMessage(uint8_t seq, const char *text, uint8_t length, uint32_t now)
	{
		if (!Messages::isValidText(text, length))
		{
			badFrame();
			return;
		}
		queueAck(seq); // always, in case our previous ack was lost
		if (seq == lastRxSeq && now - lastRxAt < DUPLICATE_WINDOW_MS)
		{
			return; // a retransmission of a message we already have
		}
		lastRxSeq = seq;
		lastRxAt = now;
		Messages::add(peer, text, length, Messages::State::Received);

		// Getting here means every byte passed its parity check and the CRC matched.
		Console::out.print(F("rx "));
		Console::out.print(peer);
		Console::out.print(F(": "));
		Console::out.write((const uint8_t *)text, length);
		Console::out.print(F("  (parity ok on all "));
		Console::out.print(lastRxChars);
		Console::out.println(F(" chars, CRC ok)"));
	}

	void onAck(uint8_t seq)
	{
		if (queueCount == 0 || queue[0].seq != seq)
		{
			return;
		}
		Messages::Entry *e = Messages::find(queue[0].id);
		if (e != nullptr)
		{
			e->state = Messages::State::Delivered; // second receipt
		}
		popMessage();
	}

	void onRateRequest(int8_t r, bool fromSelf)
	{
		if (r < 0 || r > allowedRate())
		{
			return; // no reply; the requester times out
		}
		if (requestRate >= 0 && isLeader() && !fromSelf)
		{
			return; // both asked at once: the leader's request wins
		}
		requestRate = -1;
		acceptRate = r;
	}

	void onRateAccept(int8_t r)
	{
		if (r >= 0 && r == requestRate)
		{
			requestRate = -1;
			scheduleSwitch((uint8_t)r, true);
		}
	}

	// rxBuf holds: type US src US seq US payload US crc
	void handleFrame()
	{
		const uint8_t n = rxLength;
		if (n < 10 || rxBuf[n - 3] != US || rxBuf[1] != US ||
				parseHex2(rxBuf + n - 2) != crc8(rxBuf, n - 2))
		{
			badFrame();
			return;
		}

		const char *src = rxBuf + 2;
		const char *srcEnd = (const char *)memchr(src, US, n - 2);
		const uint8_t srcLength = srcEnd ? (uint8_t)(srcEnd - src) : 0;
		const uint8_t seqAt = 2 + srcLength + 1;
		if (srcLength < 1 || srcLength > NAME_MAX || seqAt + 3 > n - 3 || rxBuf[seqAt + 2] != US)
		{
			badFrame();
			return;
		}
		for (uint8_t i = 0; i < srcLength; i++)
		{
			if (!isNameChar(src[i]))
			{
				badFrame();
				return;
			}
		}
		const int16_t seq = parseHex2(rxBuf + seqAt);
		if (seq < 0)
		{
			badFrame();
			return;
		}
		const char *payload = rxBuf + seqAt + 3;
		const uint8_t payloadLength = (uint8_t)((n - 3) - (seqAt + 3));

		const bool fromSelf = srcLength == strlen(NODE_NAME) && memcmp(src, NODE_NAME, srcLength) == 0;
		if (fromSelf && !LOOPBACK)
		{
			return; // our own beam reflected back
		}

		const uint32_t now = millis();
		heard(src, srcLength, now);
		lastRxChars = (uint8_t)(n + 2); // plus STX and ETX

		switch (rxBuf[0])
		{
		case T_HELLO:
		{
			const int8_t theirMax = parseRate(payload, payloadLength);
			if (theirMax >= 0)
			{
				peerMax = (uint8_t)theirMax;
			}
			break;
		}
		case T_MESSAGE:
			onMessage((uint8_t)seq, payload, payloadLength, now);
			break;
		case T_ACK:
			onAck((uint8_t)seq);
			break;
		case T_RATE_REQUEST:
			onRateRequest(parseRate(payload, payloadLength), fromSelf);
			break;
		case T_RATE_ACCEPT:
			onRateAccept(parseRate(payload, payloadLength));
			break;
		default:
			break; // unknown type from a newer firmware: ignore
		}
	}

	void receiveByte(uint8_t b)
	{
		rxBytes++;
		if (!parityOk(b))
		{
			rxParityErrors++;
			if (rxInFrame)
			{
				rxInFrame = false;
				badFrame();
			}
			return;
		}
		const char c = (char)(b & 0x7F);
		if (c == STX)
		{
			if (rxInFrame)
			{
				badFrame(); // the previous frame was cut short
			}
			rxInFrame = true;
			rxLength = 0;
			return;
		}
		if (!rxInFrame)
		{
			return; // noise between frames
		}
		if (c == ETX)
		{
			rxInFrame = false;
			handleFrame();
			return;
		}
		if (rxLength >= FRAME_MAX)
		{
			rxInFrame = false;
			badFrame();
			return;
		}
		rxBuf[rxLength++] = c;
	}

	/* ----------------------------------------------------------------------- */
	/* Link supervision and rate negotiation                                   */
	/* ----------------------------------------------------------------------- */

	void tick(uint32_t now)
	{
		if (linkUp && now - lastHeard > LINK_TIMEOUT_MS)
		{
			linkUp = false;
			Console::out.println(F("IR: link lost"));
			if (rate > BASE_RATE)
			{
				lowerCeiling(rate - 1);
			}
			probation = false;
			requestRate = -1;
			acceptRate = -1;
		}
		if (!linkUp)
		{
			if (rate != BASE_RATE && switchRate < 0)
			{
				scheduleSwitch(BASE_RATE, false); // where a restarted peer will be
			}
			return;
		}

		if (probation && reached(now, probationEnd))
		{
			probation = false;
			Console::out.print(F("IR: no reply at "));
			Console::out.print(RATES[rate]);
			Console::out.println(F(" baud, going back"));
			lowerCeiling(probationFrom);
			scheduleSwitch(probationFrom, false);
			return;
		}
		if (ceiling < maxRate && now - ceilingSince > CEILING_HOLD_MS)
		{
			ceiling = maxRate; // conditions may have improved: allow another climb
		}
		if (requestRate >= 0 && requestSent && reached(now, requestDeadline))
		{
			requestRate = -1;
			nextRaise = now + RAISE_RETRY_MS;
		}
		if (now - errorWindowStart > ERROR_WINDOW_MS)
		{
			errorWindowStart = now;
			errorCount = 0;
		}
		if (errorCount >= ERROR_LIMIT && rate > BASE_RATE)
		{
			errorCount = 0;
			Console::out.println(F("IR: too many bad frames"));
			lowerCeiling(rate - 1);
		}

		const bool negotiating = requestRate >= 0 || acceptRate >= 0 || switchRate >= 0 || probation;
		if (negotiating)
		{
			return;
		}
		if (rate > allowedRate())
		{
			request(allowedRate()); // either side may ask to step down
		}
		else if (isLeader() && queueCount == 0 && reached(now, nextRaise) &&
						 rate < min(allowedRate(), peerMax))
		{
			request(rate + 1);
		}
	}

} // namespace

namespace Link
{

	void begin()
	{
		const uint32_t now = millis();
		rate = BASE_RATE;
#if !LINK_OVER_WIFI
		checkPins();
#endif
		openUart(rate);
		nextHello = now;
		nextRaise = now;
		ceilingSince = now;
		errorWindowStart = now;
		Console::out.print(F("IR: "));
		Console::out.print(NODE_NAME);
#if LINK_OVER_WIFI
		Console::out.print(F(" link carried over WiFi UDP port "));
		Console::out.print(LINK_UDP_PORT);
		Console::out.print(F(" (TEST BUILD, LINK_OVER_WIFI), starting at "));
		Console::out.print(RATES[rate]);
		Console::out.println(F(" baud"));
#else
		Console::out.print(F(" on D1 (LED) / D0 (BPW40), starting at "));
		Console::out.print(RATES[rate]);
		Console::out.println(LOOPBACK ? F(" baud, LOOPBACK build") : F(" baud"));
		printPins(Console::out);
#endif
	}

	bool txOff() { return txShorted; }

	void update()
	{
		pumpTx();
#if LINK_OVER_WIFI
		WifiLink::update();
		for (int b = WifiLink::read(); b >= 0; b = WifiLink::read())
		{
			uint8_t v = (uint8_t)b;
			if (IrSim::passByte(v, RATES[rate])) // simulated beam, if turned on
			{
				receiveByte(v);
			}
		}
#else
		while (Serial1.available())
		{
			receiveByte((uint8_t)Serial1.read());
		}
#endif
		const uint32_t now = millis();
		tick(now);
		if (!txBusy)
		{
			schedule(now);
			pumpTx();
		}
	}

	uint16_t send(const char *text, uint16_t length)
	{
		if (queueCount >= QUEUE_SIZE || !Messages::isValidText(text, length))
		{
			return 0;
		}
		if (!seqSeeded) // differs per boot, so the peer never takes it for a repeat
		{
			nextSeq = (uint8_t)micros();
			seqSeeded = true;
		}
		const uint16_t id = Messages::add(NODE_NAME, text, (uint8_t)length, Messages::State::Queued);
		queue[queueCount++] = {id, nextSeq++};
		return id;
	}

	void sayHello() { nextHello = millis(); }
	uint32_t heardCount() { return heardFrames; }
	uint32_t replyWindowMs() { return replyTimeoutMs(); }
	uint32_t parityErrors() { return rxParityErrors; }

	bool lastFrame(uint16_t messageId, TxFrame &out)
	{
		if (messageId == 0 || lastMessageFrame.messageId != messageId)
		{
			return false;
		}
		out = lastMessageFrame;
		return true;
	}

	bool isUp() { return linkUp; }
	const char *peerName() { return peer; }
	uint32_t baud() { return RATES[rate]; }
	uint16_t rateSwitchCount() { return rateSwitches; }
	uint32_t maxBaud() { return RATES[maxRate]; }
	uint16_t rxBad() { return rxBadFrames; }

	void printReceiver(Print &out)
	{
#if LINK_OVER_WIFI
		WifiLink::printStatus(out);
		out.print(F("Link at "));
		out.print(RATES[rate]);
		out.print(F(" baud: bytes "));
		out.print(rxBytes);
		out.print(F(", parity errors "));
		out.print(rxParityErrors);
		out.print(F(", frames ok "));
		out.print(rxGood);
		out.print(F(", frames bad "));
		out.println(rxBadFrames);
#else
		// The other module's LED is on whenever it is idle, so with the beam
		// aligned D0 should read HIGH almost all of the time.
		const uint16_t SAMPLES = 1000;
		uint16_t highs = 0;
		for (uint16_t i = 0; i < SAMPLES; i++)
		{
			highs += digitalRead(RX_PIN) == HIGH ? 1 : 0;
			delayMicroseconds(250);
		}
		const uint32_t pct = (uint32_t)highs * 100 / SAMPLES;
		out.print(F("D0 (BPW40) HIGH "));
		out.print(pct);
		out.print(F("% of 250 ms -> "));
		if (pct >= 90)
			out.println(F("light arriving (peer LED idles on)"));
		else if (pct <= 10)
			out.println(F("dark: no beam, or too weak to reach the HIGH threshold (~3.5 V)"));
		else
			out.println(F("in between: peer is sending, or the signal is marginal/noisy"));

		out.print(F("UART at "));
		out.print(RATES[rate]);
		out.print(F(" baud: bytes "));
		out.print(rxBytes);
		out.print(F(", parity errors "));
		out.print(rxParityErrors);
		out.print(F(", frames ok "));
		out.print(rxGood);
		out.print(F(", frames bad "));
		out.println(rxBadFrames);
		out.println(F("bytes 0 = nothing decoded; many parity errors = light but garbled"));
		out.println(F("Wiring check at start-up:"));
		printPins(out);
#endif
	}

	bool setMaxBaud(uint32_t b)
	{
		for (uint8_t i = 0; i < RATE_COUNT; i++)
		{
			if (RATES[i] == b)
			{
				maxRate = i;
				ceiling = i;
				return true;
			}
		}
		return false;
	}

	void printStatus(Print &out)
	{
		if (LOOPBACK)
		{
			out.println(F("LOOPBACK BUILD: talks to itself only. Remove -D FSO_LOOPBACK for two modules."));
		}
		out.print(NODE_NAME);
		if (linkUp)
		{
			out.print(F(": link up with "));
			out.print(peer);
		}
		else
		{
			out.print(F(": no link"));
		}
		out.print(F(", "));
		out.print(RATES[rate]);
		out.print(F(" baud (max "));
		out.print(RATES[maxRate]);
		out.print(F(", ceiling "));
		out.print(RATES[ceiling]);
		out.print(F("), frames ok "));
		out.print(rxGood);
		out.print(F(" bad "));
		out.print(rxBadFrames);
		out.print(F(", queued "));
		out.println(queueCount);
#if LINK_OVER_WIFI
		WifiLink::printStatus(out);
		if (IrSim::active())
		{
			IrSim::printLabel(out);
		}
#endif
		if (txShorted)
		{
			out.println(F("TRANSMITTER OFF: D1 is shorted to 5 V (see the start-up wiring check)"));
		}
	}

}
