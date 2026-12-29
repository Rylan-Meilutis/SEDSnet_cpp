/* Port of upstream tests/test_c_identity_abi.py
 * (IdentityAbiTests.test_registry_ids_remain_u32_with_short_enums): the C
 * identity types stay 32-bit even under -fshort-enums. Built twice by CMake,
 * with and without -fshort-enums, as -std=c11 -Wall -Wextra -Werror. */
#include "sedsnet.h"
_Static_assert(sizeof(SedsDataType) == sizeof(uint32_t), "type identity ABI");
_Static_assert(sizeof(SedsDataEndpoint) == sizeof(uint32_t), "endpoint identity ABI");
_Static_assert(sizeof(SedsTypeRef) == sizeof(uint32_t), "type reference ABI");
static int distinguish(SedsDataType value) {
    switch (value) {
    case (SedsDataType)100U: return 1;
    case (SedsDataType)223048036U: return 2;
    default: return 0;
    }
}
int main(void) {
    SedsDataEndpoint endpoint = (SedsDataEndpoint)26587141U;
    return distinguish((SedsDataType)223048036U) == 2 &&
           endpoint == 26587141U ? 0 : 1;
}
