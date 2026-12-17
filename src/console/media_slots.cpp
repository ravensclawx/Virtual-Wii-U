#include "console/media_slots.h"

namespace console {

MediaSlot& TheSdSlot() { static MediaSlot s; return s; }
MediaSlot& TheUsbPort() { static MediaSlot s; return s; }

} // namespace console
