#include "../media/NebulaFrameClock.h"
#include <cassert>
int main() {
    Nebula::FrameClock c;
    assert(!c.observe(0,1));
    for (int n=1;n<=100;++n) assert(c.observe(n*0.04,n+1));
    assert(std::abs(c.period()-0.04)<0.0001);
    assert(c.keepPending(4,4.035,0.035,1));
    assert(!c.keepPending(4,4.041,0.035,1));
    assert(!c.keepPending(4,4.01,0.025,2));
    assert(!c.keepPending(4,4,0.01,0));
    assert(!c.observe(0.5,102));
    assert(!c.observe(50,103));
    c.reset();
    assert(!c.observe(3,1));
    assert(c.observe(3.1,4));
    assert(std::abs(c.period()-1.0/30)<0.0001);
}
