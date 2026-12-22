// Drive the GamePad reader at its SPI pins. No tag dump or console data required.
#include "gamepad/nfc.h"
#include "gamepad/soc.h"
#include "host/storage/atomic_file.h"
#undef NDEBUG
#include <cassert>
#include <vector>

int main() {
    namespace fs = std::filesystem;
    std::string dir = "test nfc.XXXXXX";
    assert(mkdtemp(dir.data()));
    const std::string path = dir + "/tag copy.bin";
    std::string error;
    auto original = gamepad::TagImage::Load("test", error);
    assert(host::WriteAtomic(path, [&](auto& f) { f.write(reinterpret_cast<char*>(original->pages), 540); }));
    auto tag = gamepad::TagImage::Load(path.c_str(), error);
    assert(tag);
    gamepad::Soc soc(nullptr);
    gamepad::Nfc chip(soc.Bus());
    auto send = [&](std::vector<uint8_t> msg) {
        chip.Select(true);
        chip.Send(1); chip.Send(0); chip.Send(0); chip.Send(uint8_t(msg.size()));
        for (auto b : msg) chip.Send(b);
        chip.Select(false);
    };
    auto read = [&]() {
        assert(chip.InterruptLow());
        chip.Select(true);
        chip.Send(2); chip.Send(0);
        size_t len = chip.Receive() * 256u;
        len += chip.Receive();
        std::vector<uint8_t> data(len);
        for (auto& b : data) b = chip.Receive();
        chip.Select(false);
        return data;
    };
    send({0x10, 0x21, 3, 0});
    assert(read().at(1) == 0x41 && !chip.InterruptLow());
    chip.Tag(tag);
    assert(read().at(2) == 5);
    auto command = [&](std::vector<uint8_t> bytes) {
        std::vector<uint8_t> msg{0x10, 0, 0, uint8_t(bytes.size())};
        msg.insert(msg.end(), bytes.begin(), bytes.end());
        send(msg);
        assert(read().at(2) == 6);
        return read();
    };
    assert(command({0x60}).at(10) == 0x11);
    assert(command({0x3a, 0, 57}).size() == 237);
    assert(command({0x3a, 58, 115}).size() == 237);
    assert(command({0x3a, 116, 134}).size() == 81);
    assert(command({0xa2, 8, 1, 2, 3, 4}).at(4) == 0x0a);
    assert(command({0x30, 8}).at(7) == 4);
    chip.Tag(nullptr);
    assert(command({0x30, 8}).at(2) == 8);
    assert(gamepad::TagImage::Load(path.c_str(), error)->pages[35] == 4);
    assert(!host::WriteAtomic(path + ".written", [](auto& f) { f.setstate(std::ios::badbit); }));
    assert(gamepad::TagImage::Load(path.c_str(), error)->pages[35] == 4);
    std::ofstream(path + ".written").put(0);
    assert(!gamepad::TagImage::Load(path.c_str(), error));
    fs::remove(path + ".written");
    assert(gamepad::TagImage::Load(path.c_str(), error)->pages[35] == 0);
    fs::remove_all(dir);
}
