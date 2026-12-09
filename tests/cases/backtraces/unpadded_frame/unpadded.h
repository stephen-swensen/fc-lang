/* No padding between functions, as arm64 macOS lays them out: a function
 * whose last instruction is a call into a helper that never returns then
 * ends exactly where the next function begins. */
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("align-functions=1")
#endif
#define UNPADDED 1
