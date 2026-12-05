#include "message_store.h"

#include <Arduino.h>
#include <string.h>

namespace
{
	Messages::Entry entries[Messages::CAPACITY];
	uint16_t newest = 0; // id of the newest entry, 0 = none yet
}

namespace Messages
{

	bool isValidText(const char *text, uint16_t length)
	{
		if (length < 1 || length > TEXT_MAX)
		{
			return false;
		}
		for (uint16_t i = 0; i < length; i++)
		{
			if (text[i] < 0x20 || text[i] > 0x7E)
			{
				return false;
			}
		}
		return true;
	}

	uint16_t add(const char *from, const char *text, uint8_t length, State state)
	{
		newest++;
		if (newest == 0) // after 65535 messages; ids stay non-zero
		{
			newest = 1;
			for (Entry &e : entries)
			{
				e.id = 0;
			}
		}
		Entry &e = entries[newest % CAPACITY];
		e.id = newest;
		e.stampMs = millis();
		e.state = state;
		strncpy(e.from, from, NAME_MAX);
		e.from[NAME_MAX] = '\0';
		if (length > TEXT_MAX)
		{
			length = TEXT_MAX;
		}
		memcpy(e.text, text, length);
		e.text[length] = '\0';
		return newest;
	}

	Entry *find(uint16_t id)
	{
		if (id == 0 || id > newest)
		{
			return nullptr;
		}
		Entry &e = entries[id % CAPACITY];
		return e.id == id ? &e : nullptr;
	}

	uint16_t oldestId()
	{
		return newest < CAPACITY ? 1 : newest - CAPACITY + 1;
	}

	uint16_t newestId() { return newest; }

}
