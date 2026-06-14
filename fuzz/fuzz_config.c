/* libFuzzer harness for the wayrdp.conf parser. Build with:
 *   CC=clang cmake -S . -B build-fuzz -DWAYRDP_FUZZ=ON && cmake --build build-fuzz
 *   ./build-fuzz/fuzz_config -max_total_time=60 */
#include <stddef.h>
#include <stdint.h>

#include "config.h"

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
	wayrdp_server_config cfg = { 0 };
	const char*          allow[32] = { 0 };
	size_t               allow_n = 0;
	wayrdp_config_parse((const char*)data, size, &cfg, allow, 32, &allow_n);
	return 0;
}
