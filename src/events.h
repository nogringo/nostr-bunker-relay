#pragma once

#include <secp256k1_schnorrsig.h>

#include "golpe.h"

#include "Bytes32.h"
#include "PackedEvent.h"



std::string nostrJsonToPackedEvent(const tao::json::value &v);
Bytes32 nostrHash(const tao::json::value &origJson);

bool verifySig(secp256k1_context* ctx, std::string_view sig, std::string_view hash, std::string_view pubkey);
void verifyNostrEvent(secp256k1_context *secpCtx, PackedEventView packed, const tao::json::value &origJson);
void verifyEventTimestamp(PackedEventView packed);
bool isProtectedEvent(PackedEventView packed);

// Drops unknown top-level fields, and checks the size of the result
std::string normalizeEventJson(const tao::json::value &origJson);
