
#pragma once

#include <cstdlib>
#include <vector>

#include "app/sat/data/clause.hpp"
#include "app/sat/data/clause_metadata.hpp"
#include "app/sat/sharing/buffer/buffer_builder.hpp"
#include "app/sat/sharing/buffer/buffer_reader.hpp"

inline std::vector<int> filterBufferByVariableRange(std::vector<int>& buffer, int minVar, int maxVar,
        int& nbKeptClauses, int& nbKeptLits, int* nbDroppedClauses = nullptr, int maxLen = 0) {

    nbKeptClauses = 0;
    nbKeptLits = 0;
    int nbDropped = 0;

    BufferReader reader(buffer.data(), buffer.size(), 255, false);
    BufferBuilder builder(-1, 255, false);
    builder.setFreeClauseLengthLimit(0);
    while (true) {
        const Mallob::Clause& clause = reader.getNextIncomingClause();
        if (!clause.begin) break;
        bool admissible = maxLen <= 0 || clause.size - ClauseMetadata::numInts() <= maxLen;
        for (int i = ClauseMetadata::numInts(); admissible && i < clause.size; i++) {
            const int var = std::abs(clause.begin[i]);
            if (var < minVar || var > maxVar) {
                admissible = false;
                break;
            }
        }
        if (!admissible) {
            nbDropped++;
            continue;
        }
        builder.append(clause);
        nbKeptClauses++;
        nbKeptLits += clause.size - ClauseMetadata::numInts();
    }
    if (nbDroppedClauses) *nbDroppedClauses = nbDropped;
    return builder.extractBuffer();
}
