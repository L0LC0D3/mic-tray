#include "app.hpp"
#include "platform.hpp"

int main() {
    if (!platform_init()) return 1;
    if (!acquire_single_instance()) return 0;
    return App{}.run();
}
