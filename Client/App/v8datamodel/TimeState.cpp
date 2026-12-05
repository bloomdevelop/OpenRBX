#include "v8datamodel/TimeState.h"

#include "util/Timer.h"

namespace RBX {

TimeState::TimeState() : totalVirtualTime(0), frameCount(0), fps(0), fpsStart(getRealTime())
{
}

void TimeState::clear()
{
	totalVirtualTime = 0;
	frameCount = 0;
	fps = 0;
	fpsStart = getRealTime();
}

void TimeState::frame()
{
	double now = getRealTime();
	++frameCount;
	if (now - fpsStart >= 1.0) {
		fps = frameCount / (now - fpsStart);
		frameCount = 0;
		fpsStart = now;
	}
}

double TimeState::getFPS() const
{
	return fps;
}

} // namespace RBX
