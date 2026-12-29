#pragma once
// Tamper-evident Block-Win & Record-Share Proof Vault.
// Persists the top 3 cryptographic share/block proofs (exact 80-byte Bitcoin
// block header + hash + pool/job metadata) in NVS ("proofs") and exposes them
// via GET /api/proofs. Blocks always rank ahead of non-block shares.

#include <stdint.h>
#include <string.h>

#include "cJSON.h"
#include "mining/work.h"

namespace proofs {

inline void build_header(const Work &w, uint32_t nonce, uint32_t version, uint8_t hdr[80])
{
    memcpy(hdr + 0, &version, 4);
    memcpy(hdr + 4, w.prev_hash, 32);
    memcpy(hdr + 36, w.merkle_root, 32);
    memcpy(hdr + 68, &w.ntime, 4);
    memcpy(hdr + 72, &w.nbits, 4);
    memcpy(hdr + 76, &nonce, 4);
}

void load();
void flush();  // called by the low-priority nvs_flush worker
void record(const Work &w, uint32_t nonce, uint32_t version, const uint8_t hash_le[32], double diff,
            bool is_block, int chip, uint32_t height);
cJSON *json();

} // namespace proofs
