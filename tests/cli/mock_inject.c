#include <stdlib.h>

__attribute__((constructor)) static void scry_mock_inject(void) {
    setenv("SCRY_MOCK_INJECTED", "1", 1);
}
