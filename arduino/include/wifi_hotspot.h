#pragma once

#include <Print.h>

namespace Hotspot
{
	void begin();
	void update();
	bool isUp();
	void printStatus(Print &out);
}
