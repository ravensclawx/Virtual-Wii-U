#pragma once
// The Mac's camera, standing in for the GamePad's camera sensor (the GamePad's sensor
// is given its pictures from outside). It is opened only while the GamePad's software has the camera taking
// pictures, and closed again when it stops.
namespace app {

// Call from the main thread, often. `wanted`: the GamePad's camera is on. `give`: where the pictures go
// (640 x 480, bytes R G B x; null when there is nothing to see), from a thread of the camera's own.
void HostCamera(bool wanted, void (*give)(const unsigned char* rgbx));

} // namespace app
