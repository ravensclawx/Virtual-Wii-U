#include "host/radio/windows_adapter.h"
#include "host/radio/usb_transport.h"
#include <cstdio>
#include <cstring>

int main(int argc, char** argv) {
    using winadapter::Model;
    if (!Model(L"usb\\vid_0846&pid_9055\\test") || Model(L"USB\\VID_0846&PID_9055&MI_00\\test") ||
        Model(L"USB\\VID_0846&PID_90550\\test") || Model(L"PCI\\VID_0846&PID_9055\\test") ||
        Model(L"USB\\VID_0000&PID_0000\\test")) return 1;
    if (argc == 1) return 0;
    if (argc != 2 || strcmp(argv[1], "--hardware")) return 2;
    int found = 0, opened = 0;
    winadapter::Visit([&](const auto& device, auto, auto&) {
        ++found;
        printf("%s WinUSB=%d\n", device.model->name, device.winusb);
        if (!device.winusb) return true;
        host::radio::UsbTransport usb;
        std::string error;
        if (usb.Open(device.model->vid, device.model->pid, 0, error) &&
            usb.FindBulkPipe(true) && usb.FindBulkPipe(false)) ++opened;
        else fprintf(stderr, "USB failed: %s\n", error.c_str());
        return true;
    });
    printf("Adapters: %d, bulk IN and OUT ready: %d\n", found, opened);
    return found && opened == found ? 0 : 3;
}
