#include "test_framework.h"

// Usage: tests [substring]   — runs the tests whose name contains the substring.
int main(int argc, char** argv) {
    std::string filter = argc > 1 ? argv[1] : "";
    int run = 0, failed = 0;
    for (const testing::TestCase& t : testing::registry()) {
        if (t.name.find(filter) == std::string::npos) continue;
        ++run;
        try {
            t.body();
        } catch (const testing::Failure& f) {
            ++failed;
            std::cout << "FAIL " << t.name << "\n     " << f.message << "\n";
        } catch (const std::exception& e) {
            ++failed;
            std::cout << "FAIL " << t.name << "\n     unexpected exception: " << e.what() << "\n";
        }
    }
    std::cout << run - failed << "/" << run << " tests passed\n";
    return failed == 0 ? 0 : 1;
}
