#include "GlobalClockWallClock.h"

#include "globalclock.h"

double GlobalClockWallClock::nowSeconds() const
{
    return GlobalClock::instance().wallSeconds();
}
