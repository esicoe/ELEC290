#pragma once

#include <Print.h>
#include <stdint.h>

// SIMULATED IR channel, WiFi test build only (LINK_OVER_WIFI). It measures
// nothing: it applies a model of this project's IR hardware (940 nm LED at
// ~18 mA through R1 200R, BPW40 with R6 = 12k into the ATmega4809's D0) to
// every byte this board sends or receives over WiFi. The link's real parity,
// CRC and retry code then meets the errors the beam would make at a given
// distance and ambient light. Turn it on for ONE board: that board's traffic
// in both directions goes through the model. Parameters are in ir_sim.cpp;
// the ones marked ASSUMED are estimates to replace with measurements.
namespace IrSim
{
	enum class Light : uint8_t
	{
		Night,
		Indoor,
		Day
	};

	/** @brief  Turns the model on. distanceTenths: LED to BPW40 in 0.1 cm
	 *          (5-2000). */
	void set(uint16_t distanceTenths, Light light);
	void off();
	bool active();

	/** @brief  One byte through the simulated beam at `baud`. May flip data or
	 *          parity bits; returns false if the start or stop bit was hit
	 *          (the byte is lost). Does nothing while the model is off. */
	bool passByte(uint8_t &b, uint32_t baud);

	/** @brief  One line naming the simulated condition, for labels. */
	void printLabel(Print &out);

	/** @brief  Condition, modelled D0 levels and noise, and error counters. */
	void printStatus(Print &out);
}
