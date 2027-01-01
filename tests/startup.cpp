#include "session/startup.h"

#include <cstdio>
#include <fstream>
#include <thread>

using namespace flux;

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "line %d failed: %s\n", __LINE__, #expr); return 1; } } while (false)

int main()
{
    const std::filesystem::path directory = "startup-test";
    std::filesystem::create_directories(directory);
    startup::mark("ignored");
    startup::open(directory, false, 1000);
    startup::mark("texture_pulled", {}, 1100);
    startup::mark("texture_pulled", {}, 2100);
    std::thread encoder([] { startup::mark("milestone", "worker", 1200); });
    startup::mark("milestone", "worker", 1200);
    encoder.join();
    startup::failure("test_device_init", E_FAIL);
    startup::failure("test_device_init", E_UNEXPECTED);
    startup::failure("canvas", DXGI_ERROR_DEVICE_REMOVED);
    startup::mark("exit", "test_init_failure");

    // Read while the writer is alive. Every milestone must already be visible.
    std::ifstream input(directory / "viewer-startup.csv");
    std::string row;
    CHECK(std::getline(input, row) && row == "event,time_us,detail");
    CHECK(std::getline(input, row) && row == "process_enter,1000,");
    CHECK(std::getline(input, row) && row == "texture_pulled,1100,");
    CHECK(std::getline(input, row) && row == "milestone,1200,worker");
    CHECK(std::getline(input, row) && row.starts_with("failure,") && row.ends_with(",test_device_init|0x80004005|na"));
    CHECK(std::getline(input, row) && row.starts_with("failure_canvas,") && row.ends_with(",canvas|0x887A0005|na"));
    CHECK(std::getline(input, row) && row.starts_with("exit,") && row.ends_with(",test_init_failure"));
    CHECK(!std::getline(input, row));
    return 0;
}
