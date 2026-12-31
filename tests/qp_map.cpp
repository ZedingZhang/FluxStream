#include "roi/qp_map.h"

#include <cstdio>
#include <limits>

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; } } while (false)

int main()
{
    flux::QpMap map(1920, 1080);
    const auto& bytes = map.bytes();
    CHECK(map.columns() == 120 && map.rows() == 68 && bytes.size() == 8160);
    CHECK(std::count(bytes.begin(), bytes.end(), 0) == 8160);
    map.set({0, 0, 16, 16}, -5);
    map.set({15, 15, 17, 17}, -3);
    CHECK(bytes[0] == -3 && bytes[1] == -3 && bytes[120] == -3 && bytes[121] == -3);
    CHECK(std::count(bytes.begin(), bytes.end(), -3) == 4);
    map.clear();
    map.set({1919,1079,1920,1080}, -5);
    map.set({0,1080,1920,1088}, -8); // bottom padding is not visible
    CHECK(bytes.back() == -5 && std::count(bytes.begin(), bytes.end(), 0) == 8159);
    map.set({std::numeric_limits<int>::min(),-3,16,16}, 4);
    map.set({1920,0,std::numeric_limits<int>::max(),8}, 3);
    map.set({31,0,31,17}, -9);
    map.set({32,0,26,16}, -9);
    CHECK(bytes[0] == 4 && std::count(bytes.begin(), bytes.end(), 0) == 8158);
    map.clear();
    map.set({96,192,864,864}, -5);
    CHECK(std::count(bytes.begin(), bytes.end(), -5) == 48 * 42);
    CHECK(bytes[12 * 120 + 6] == -5 && bytes[12 * 120 + 54] == 0);
    CHECK(bytes[54 * 120 + 6] == 0 && bytes[12 * 120 + 66] == 0);
    map.clear();
    map.set({1056,192,1824,864}, -5);
    CHECK(bytes[12 * 120 + 6] == 0 && bytes[12 * 120 + 66] == -5);
    CHECK(flux::QpMap(1280,720).bytes().size() == 3600);
    CHECK(flux::QpMap(17,1).bytes().size() == 2);
    try { flux::QpMap bad(0, 1); return 1; } catch (const std::invalid_argument&) {}
    try { map.set({0,0,1,1}, -52); return 1; } catch (const std::invalid_argument&) {}
    return 0;
}
