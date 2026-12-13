#pragma once

#include <parallel_hashmap/phmap.h>
#include <parallel_hashmap/btree.h>

using namespace phmap;


#include "constants.h"
#include "Bytes32.h"


Bytes32 sha256(std::string_view inp);
std::string renderIP(std::string_view ipBytes);
std::string renderSize(uint64_t si);
std::string renderPercent(double p);
std::string parseIP(const std::string &ip);
void parseCommaSeparatedKinds(std::string_view str, flat_hash_set<uint64_t> &out);
