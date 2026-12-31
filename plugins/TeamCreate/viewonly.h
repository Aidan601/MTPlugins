// View only on this PC: the map cannot be changed.
#pragma once

namespace viewonly
{
    void Install();   // main thread, once at load
    void Tell();      // the user tried to change something: say why it did not work, at most every 30 s
}
