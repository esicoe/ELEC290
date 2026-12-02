#include "ir_sim.h"

#include "node_config.h"

#if LINK_OVER_WIFI // the IR build has the real beam

#include <Arduino.h>
#include <math.h> // expf only

namespace
{

	/* --------------------------------------------------------------------- */
	/* Model parameters                                                      */
	/* --------------------------------------------------------------------- */

	// Transmitter: 5 V - LED (~1.25 V) - 2N3904 (~0.1 V) across R1 200R = ~18 mA.
	const float LED_MW_PER_SR = 15.0f; // ASSUMED: typical 5 mm 940 nm LED at 18-20 mA (10-20 mW/sr)

	// Receiver: BPW40 emitter follower into R6, read by D0.
	const float SENS_MA_PER_MW_CM2 = 2.0f; // BPW40 light current, typ, 950 nm, VCE = 5 V
	const float AMBIENT_MA_PER_LUX = 0.002f; // ~2 uA per lux (illuminant A), project notes
	const float R6_KOHM = 12.0f;
	const float V_SAT = 4.6f; // 5 V minus the BPW40's saturation voltage
	const float V_IH = 3.5f;	// ATmega4809: input reads HIGH above 0.7 VDD
	const float V_IL = 1.5f;	// and LOW below 0.3 VDD
	const float NOISE_V = 0.03f; // ASSUMED: rms noise on D0 in the dark

	// A saturated BPW40 is slow to turn off, so each LED-on bit stretches into
	// the next bit. Delay = 12 us + 10 us x ln(overdrive), jitter 4 us rms.
	// ASSUMED: fitted to the 2026-11-25 loopback (clean at 9600 baud, failing
	// at 19200, LED a few cm from the BPW40).
	const float DELAY_BASE_US = 12.0f;
	const float DELAY_PER_LN_US = 10.0f;
	const float JITTER_US = 4.0f;

	struct Preset
	{
		const char *name;
		uint16_t lux;	// light on the sensor's face, ASSUMED
		float flicker; // rms ripple of the ambient level (mains lamps: 100/120 Hz)
	};
	const Preset PRESETS[] = {
			{"night", 1, 0.0f},
			{"indoor", 30, 0.2f},
			{"day", 150, 0.02f},
	};

	/* --------------------------------------------------------------------- */
	/* State                                                                 */
	/* --------------------------------------------------------------------- */

	bool on = false;
	uint16_t distanceTenths = 0;
	IrSim::Light light = IrSim::Light::Night;
	uint16_t lux = 0;

	// Derived from the condition
	float vOn = 0;		 // D0 while the LED is on, volts
	float vOff = 0;		 // D0 while the LED is off (ambient only)
	float sigma = 0;		 // rms noise, volts
	float delayUs = 0;	 // turn-off delay

	// Per-bit hit thresholds (probability x 2^32) at cachedBaud
	uint32_t cachedBaud = 0;
	uint32_t thOn = 0;	 // LED-on bit read as off
	uint32_t thOff = 0;	 // LED-off bit read as on (no on->off transition before it)
	uint32_t thAfterOn = 0; // LED-off bit right after an LED-on bit (adds the delay)

	uint32_t rng = 1;
	uint32_t bytes = 0, flips = 0, lost = 0;

	/** Upper tail of the standard normal distribution (Abramowitz & Stegun
	 *  26.2.17, error < 7.5e-8). */
	float q(float x)
	{
		if (x < 0)
		{
			return 1.0f - q(-x);
		}
		const float t = 1.0f / (1.0f + 0.2316419f * x);
		const float poly =
				t * (0.319381530f + t * (-0.356563782f + t * (1.781477937f + t * (-1.821255978f + t * 1.330274429f))));
		return 0.3989422804f * expf(-0.5f * x * x) * poly;
	}

	/** ln(x) for x >= 1, to about 0.06 (avoids pulling logf into flash). */
	float lnApprox(float x)
	{
		uint8_t n = 0;
		while (x >= 2.0f)
		{
			x *= 0.5f;
			n++;
		}
		return 0.6931472f * ((float)n + (x - 1.0f)); // log2 of the mantissa ~ x - 1
	}

	uint32_t threshold(float p)
	{
		if (p <= 0.0f)
		{
			return 0;
		}
		if (p >= 1.0f)
		{
			return 0xFFFFFFFFUL;
		}
		return (uint32_t)(p * 4294967295.0f);
	}

	uint32_t next() // xorshift32
	{
		rng ^= rng << 13;
		rng ^= rng >> 17;
		rng ^= rng << 5;
		return rng;
	}

	bool hit(uint32_t th) { return th != 0 && next() < th; }

	void derive()
	{
		const float cm = distanceTenths / 10.0f;
		const float irradiance = LED_MW_PER_SR / (cm * cm); // mW/cm2 on the BPW40
		const float signalMa = SENS_MA_PER_MW_CM2 * irradiance;
		const float ambientMa = AMBIENT_MA_PER_LUX * lux;
		vOff = min(ambientMa * R6_KOHM, V_SAT);
		vOn = min((signalMa + ambientMa) * R6_KOHM, V_SAT);
		sigma = NOISE_V + PRESETS[(uint8_t)light].flicker * vOff;
		const float overdrive = (signalMa + ambientMa) * R6_KOHM / V_SAT;
		delayUs = DELAY_BASE_US + DELAY_PER_LN_US * lnApprox(overdrive > 1.0f ? overdrive : 1.0f);
		cachedBaud = 0;
	}

	/** Per-bit error probabilities at `baud`. */
	void probabilities(uint32_t baud, float &pOn, float &pOff, float &pTiming)
	{
		pOn = q((vOn - V_IH) / sigma);
		pOff = q((V_IL - vOff) / sigma);
		const float halfBitUs = 500000.0f / (float)baud; // the UART samples mid-bit
		pTiming = q((halfBitUs - delayUs) / JITTER_US);
	}

	void refresh(uint32_t baud)
	{
		if (baud == cachedBaud)
		{
			return;
		}
		float pOn, pOff, pTiming;
		probabilities(baud, pOn, pOff, pTiming);
		thOn = threshold(pOn);
		thOff = threshold(pOff);
		thAfterOn = threshold(pOff + pTiming - pOff * pTiming);
		cachedBaud = baud;
	}

	uint32_t rounded(float x) { return (uint32_t)(x + 0.5f); }

} // namespace

namespace IrSim
{

	void set(uint16_t tenths, Light l)
	{
		distanceTenths = tenths;
		light = l;
		lux = PRESETS[(uint8_t)l].lux;
		rng = micros() | 1;
		bytes = flips = lost = 0;
		on = true;
		derive();
	}

	void off() { on = false; }
	bool active() { return on; }

	bool passByte(uint8_t &b, uint32_t baud)
	{
		if (!on)
		{
			return true;
		}
		refresh(baud);
		bytes++;
		// Start bit: LED off right after the idle line (LED on)
		if (hit(thAfterOn))
		{
			lost++;
			return false;
		}
		uint8_t prev = 0;
		for (uint8_t i = 0; i < 8; i++)
		{
			const uint8_t v = (b >> i) & 1;
			const uint32_t th = v ? thOn : (prev ? thAfterOn : thOff);
			if (hit(th))
			{
				b ^= (uint8_t)(1 << i);
				flips++;
			}
			prev = v;
		}
		if (hit(thOn)) // stop bit: LED on
		{
			lost++;
			return false;
		}
		return true;
	}

	void printLabel(Print &out)
	{
		out.print(F("SIMULATED IR channel (model, not a measurement): "));
		out.print(distanceTenths / 10);
		out.print('.');
		out.print(distanceTenths % 10);
		out.print(F(" cm, "));
		out.print(PRESETS[(uint8_t)light].name);
		out.print(F(" ("));
		out.print(lux);
		out.println(F(" lux on the sensor)"));
	}

	void printStatus(Print &out)
	{
		if (!on)
		{
			out.println(F("simulated IR channel off: plain WiFi, no errors added"));
			return;
		}
		printLabel(out);
		out.print(F("  D0 level: LED on "));
		out.print(rounded(vOn * 1000.0f));
		out.print(F(" mV (HIGH needs >= 3500), LED off "));
		out.print(rounded(vOff * 1000.0f));
		out.print(F(" mV (LOW needs <= 1500), noise "));
		out.print(rounded(sigma * 1000.0f));
		out.print(F(" mV rms, BPW40 turn-off delay "));
		out.print(rounded(delayUs));
		out.println(F(" us"));
		out.print(F("  so far: bytes through the model "));
		out.print(bytes);
		out.print(F(", bits flipped "));
		out.print(flips);
		out.print(F(", bytes lost "));
		out.println(lost);
	}

} // namespace IrSim

#endif // LINK_OVER_WIFI
