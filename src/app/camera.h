#pragma once
#include <string>
#include <vector>
// The host's camera, standing in for the GamePad's camera sensor (PHILOSOPHY.md rule 6: the GamePad's sensor
// is given its pictures from outside). It is opened only while the GamePad's software has the camera taking
// pictures, and closed again when it stops.
namespace app {

// Call from the main thread, often. `wanted`: the GamePad's camera is on. `give`: where the pictures go
// (640 x 480, bytes R G B x; null when there is nothing to see), called from within HostCamera. The newest frame
// of the host's camera is taken each call, cut to 4:3 from the middle and scaled. With no camera it looks again
// every 2 s while wanted; `device` picks a camera by name (empty: VWU_CAMERA env var or the first available).
void HostCamera(bool wanted, void (*give)(const unsigned char* rgbx), const std::string& device = {});
std::vector<std::string> ListCameras();

} // namespace app
