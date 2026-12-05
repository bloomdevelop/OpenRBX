#ifndef V8DATAMODEL_TIMESTATE_H
#define V8DATAMODEL_TIMESTATE_H

#include <G3D/Stopwatch.h>

namespace RBX {

class TimeState
{
public:
	TimeState();

	void clear();

	void frame();
	double getFPS() const;

	G3D::Stopwatch simulationStopwatch;
	float totalVirtualTime;

private:
	int frameCount;
	double fps;
	double fpsStart;
};

} // namespace RBX

#endif // V8DATAMODEL_TIMESTATE_H
