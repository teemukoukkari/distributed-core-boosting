
#pragma once

#include <functional>
#include <cstdint>

#include "app/maxsat/encoding/cardinality_encoding.hpp"
#include "app/maxsat/maxsat_instance.hpp"
#include "rustsat.h"
#include "util/logger.hpp"

class PolynomialWatchdog : public CardinalityEncoding {
private:
    RustSAT::DynamicPolyWatchdog* _enc {nullptr};
    bool _vars_reserved {false};
    size_t _range_min {0};
    size_t _range_max {SIZE_MAX}; // for permanent bound updates
public:
    PolynomialWatchdog(unsigned int nbVars, const std::vector<MaxSatInstance::ObjectiveTerm>& objective) : CardinalityEncoding(nbVars, objective) {
        _enc = RustSAT::dpw_new();
        for (auto& term : objective) RustSAT::dpw_add(_enc, term.lit, term.factor);
    }
    virtual void doEncode(size_t min, size_t ub, size_t max) override {
        //max = std::max(max, ub);
        assert(min <= ub && ub <= max);
        if (!_vars_reserved) {
            RustSAT::dpw_reserve(_enc, &_nb_vars);
            RustSAT::dpw_limit_range(_enc, min, max,
                &cardinality_encoding_add_literal, this);
            _range_min = min;
            _range_max = max;
            _vars_reserved = true;
        }
        RustSAT::dpw_encode_ub(_enc, ub, ub, &_nb_vars,
            &cardinality_encoding_add_literal, this);
    }
    virtual void doEnforce(size_t bound) override {
        RustSAT::dpw_enforce_ub(_enc, bound, &cardinality_encoding_add_assumption, this);
    }
    virtual void hardenBound(size_t bound) override {
        assert(_vars_reserved);
        if (bound >= _range_max) return;
        RustSAT::dpw_limit_range(_enc, _range_min, bound, &cardinality_encoding_add_literal, this);
        _range_max = bound;
    }
    virtual ~PolynomialWatchdog() {
        RustSAT::dpw_drop(_enc);
    }
};
