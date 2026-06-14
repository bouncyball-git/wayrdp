/* libFuzzer harness for the kscreen-doctor JSON desktop-size parser. Build with:
 *   CC=clang cmake -S . -B build-fuzz -DWAYRDP_FUZZ=ON && cmake --build build-fuzz
 *   ./build-fuzz/fuzz_kscreen -max_total_time=60 */
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "input/pointer.h"

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
	/* The parser expects a NUL-terminated string. */
	char* s = malloc(size + 1);
	if (!s)
		return 0;
	memcpy(s, data, size);
	s[size] = '\0';

	int w = 0, h = 0;
	wayrdp_pointer_parse_desktop(s, &w, &h);

	free(s);
	return 0;
}
