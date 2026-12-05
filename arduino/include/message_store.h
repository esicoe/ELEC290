#pragma once

#include <stdint.h>

#include "node_config.h"

// The last few messages, sent and received, for the web UI to show.
namespace Messages
{
	const uint8_t CAPACITY = 8;
	const uint8_t TEXT_MAX = 120; // MAX_MESSAGE_LENGTH in web/src/api.ts

	enum class State : uint8_t
	{
		Queued,		// ours, waiting to go out over IR
		Sent,		// ours, transmitted over IR at least once
		Delivered,	// ours, acknowledged by the other module
		Failed,		// ours, never acknowledged
		Received	// theirs
	};

	struct Entry
	{
		uint16_t id;		// 1, 2, 3, ... in arrival order; never reused while running
		uint32_t stampMs; // millis() when stored
		State state;
		char from[NAME_MAX + 1];
		char text[TEXT_MAX + 1];
	};

	/** @brief  True if text is 1-TEXT_MAX printable ASCII characters (0x20-0x7E). */
	bool isValidText(const char *text, uint16_t length);

	/** @brief  Stores a message, dropping the oldest if full. Returns its id. */
	uint16_t add(const char *from, const char *text, uint8_t length, State state);

	/** @brief  The entry with this id, or nullptr if it has been dropped. */
	Entry *find(uint16_t id);

	/** @brief  Ids of the oldest and newest stored messages; newest is 0 if none. */
	uint16_t oldestId();
	uint16_t newestId();
}
