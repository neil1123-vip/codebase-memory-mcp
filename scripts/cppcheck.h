/* C11 has stdint.h. Keep yyjson's C89 fallback from redefining uint32_t.
 * A command-line -D would also change Cppcheck's configuration discovery. */
#define YYJSON_HAS_STDINT_H 1
