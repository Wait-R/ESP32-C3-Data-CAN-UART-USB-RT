#pragma once
#include <stddef.h>
#include <stdint.h>

typedef uint32_t psa_algorithm_t;
typedef int32_t psa_status_t;
enum { PSA_SUCCESS = 0, PSA_ALG_SHA_256 = 0x02000009 };

psa_status_t psa_hash_compute(psa_algorithm_t algorithm, const uint8_t *input, size_t length,
                              uint8_t *output, size_t capacity, size_t *written);
