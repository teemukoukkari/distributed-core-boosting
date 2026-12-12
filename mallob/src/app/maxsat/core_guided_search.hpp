#pragma once

#include "app/incsat/inc_sat_controller.hpp"
#include "app/maxsat/interval_search.hpp"
#include "app/maxsat/maxsat_instance.hpp"
#include "app/sat/job/sat_constants.h"
#include "core/dtask_tracker.hpp"
#include "data/job_description.hpp"
#include "interface/api/api_connector.hpp"
#include "robin_set.h"
#include "rustsat.h"
#include "util/logger.hpp"
#include "util/params.hpp"
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <climits>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <unistd.h>
#include <vector>

class CoreGuidedSearch {

private:
    const Parameters& _params;
    MaxSatInstance& _global_instance; // used to calculate costs of solutions
    std::unique_ptr<IncSatController> _stream_wrapper;

    MaxSatInstance _instance; // The working instance (may be incomplete)
    size_t _formula_pos {0}; // instance terms already added to _stream_wrapper
    std::atomic<int> _nb_submitted_vars {0}; // vars already added to _stream_wrapper

    std::atomic<size_t> _encoded_cost {0};
    std::vector<std::pair<std::vector<int>, size_t>> _cores; // unrelaxed

    std::atomic<size_t> _best_global_cost {ULONG_MAX};
    std::vector<int> _best_global_solution;
    std::mutex _best_global_mutex;

    std::atomic<size_t> _global_lower_bound {0};
    std::atomic<size_t> _global_upper_bound {ULONG_MAX};

    std::atomic<bool> _new_reformulated_available {false};
    size_t _last_reformulated_at {0};
    std::chrono::steady_clock::time_point _last_reformulation_time;
    std::unique_ptr<MaxSatInstance> _reformulated_instance;
    std::mutex _reformulated_instance_mutex;

    size_t _objective_sum {0};
    size_t _core_size_sum {0};
    size_t _core_size_count {0};

    static constexpr double STRAT_DIVERSITY_ALPHA = 1.25;
    static constexpr double STRAT_MIN_NEW_LITS_SHARE = 0.1;
    size_t _strat_level {ULONG_MAX};
    size_t _nb_hardened {0};

    bool _hard_clauses_unsat {false};
    std::atomic<bool> _interrupt {false};
    std::thread _thread;

public:
    CoreGuidedSearch(const Parameters& params, APIConnector& api, JobDescription& desc, DTaskTracker& tracker,
            MaxSatInstance& instance, const std::string& sharingGroup = "", int sharingMaxVar = -1,
            bool clientSharing = false) :
        _params(params), _global_instance(instance),
        _stream_wrapper(std::make_unique<IncSatController>(params, api, desc, tracker)),
        _instance(instance.formula.data(), instance.formula.size()),
        _last_reformulation_time(std::chrono::steady_clock::now()) {

        bool distributed = _params.maxSatCoreGuidedDistributed();
        if (!distributed) {
            if (!_params.internalStreamProcessor()) {
                LOG(V0_CRIT, "[ERROR] CG: -maxsat-cg-distributed=0 requires -isp=1\n");
                abort();
            }
            if (!sharingGroup.empty()) {
                LOG(V1_WARN, "[WARN] CG: the core-guided search does not share its clauses with the searchers when -maxsat-cg-distributed=0\n");
            }
        }

        _stream_wrapper->initInteractiveSolving(distributed);
        if (distributed) {
            _stream_wrapper->getMallobProcessor()->setInitialSize(instance.nbVars,
                desc.getAppConfiguration().fixedSizeEntryToInt("__NC"));
            if (!sharingGroup.empty()) {
                _stream_wrapper->getMallobProcessor()->setGroupId(sharingGroup, 1, sharingMaxVar, clientSharing);
            }
        }

        _instance.preprocessLayer = instance.preprocessLayer;
        _instance.objective = instance.objective;
        _instance.nbVars = instance.nbVars;
        _instance.encodedCost = 0;
        _instance.bestCost = ULONG_MAX;
        _objective_sum = instance.sumOfWeights;
        _global_lower_bound = instance.lowerBound;
        _global_upper_bound = instance.upperBound;

        if (instance.bestCost == ULONG_MAX) { // solve to get initial UB
            auto [resultCode, solution] = solveBlocking({});
            if (resultCode == RESULT_UNSAT) {
                _hard_clauses_unsat = true;
                return;
            }
            if (resultCode != RESULT_SAT) return; // no solution found
            processSolveResult(resultCode, solution);
        } else { // solution alreaady known (preprocessing)
            _best_global_cost = instance.bestCost;
        }

        if (_params.maxSatCoreGuidedHeuristic() != 0) { // not plain core-guided
            saveReformulatedInstance();
        }
    }

    ~CoreGuidedSearch() {
        stop();
        LOG(V2_INFO, "CG: Destructed core-guided search\n");
    }

    void run() {
        assert(!_thread.joinable());
        if (_hard_clauses_unsat) return;
        _thread = std::thread([this]() {
            const auto startTime = std::chrono::steady_clock::now();
            while (_encoded_cost < _best_global_cost && !_interrupt) {
                auto [resultCode, solution] = solveBlocking(chooseAssumptions());
                if (_interrupt) break;
                if (resultCode != RESULT_SAT && resultCode != RESULT_UNSAT) {
                    LOG(V2_INFO, "CG: Solver call returned UNKNOWN\n");
                    break;
                }
                processSolveResult(resultCode, solution);
                const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                    std::chrono::steady_clock::now() - startTime).count();
                if (_params.maxSatCoreGuidedTimeout() > 0 && elapsed > _params.maxSatCoreGuidedTimeout()) {
                    LOG(V2_INFO, "CG: Timeout reached\n");
                    break;
                }
            }
            LOG(V2_INFO, "CG: Terminating core-guided search\n");
            _stream_wrapper->getStream().interrupt();
            _stream_wrapper->finalize();
        });
    }

    void stop() {
        _interrupt = true;
        if (_thread.joinable()) _thread.join();
    }

    bool hardClausesUnsat() const {
        return _hard_clauses_unsat;
    }
    bool hasSolution() const {
        return _best_global_cost < ULONG_MAX;
    }
    size_t getEncodedCost() const {
        return _encoded_cost;
    }
    size_t getBestGlobalCost() const {
        return _best_global_cost;
    }
    std::vector<int> getBestGlobalSolution() {
        std::lock_guard<std::mutex> lock(_best_global_mutex);
        return _best_global_solution;
    }

    void setGlobalBounds(size_t lowerBound, size_t upperBound) {
        _global_lower_bound = lowerBound;
        _global_upper_bound = upperBound;
    }

    bool hasNewReformulatedInstance() const {
        return _new_reformulated_available;
    }
    std::unique_ptr<MaxSatInstance> getReformulatedInstance() {
        std::lock_guard<std::mutex> lock(_reformulated_instance_mutex);
        assert(_new_reformulated_available);
        _new_reformulated_available = false;
        return std::move(_reformulated_instance);
    }

    int getNbSubmittedVars() const {
        return _nb_submitted_vars;
    }

    void addCrossSharedClauses(std::vector<int>& clauseBuf) {
        if (_stream_wrapper->hasStream()) _stream_wrapper->forwardAsyncRedundantClauses(clauseBuf);
    }

private:
    std::pair<int, std::vector<int>> solveBlocking(std::vector<int>&& assumptions) {
        std::vector<int> newLits(_instance.formula.begin() + _formula_pos, _instance.formula.end());
        bool ok = _stream_wrapper->solveNextRevisionNonblocking(std::move(newLits), std::move(assumptions));
        assert(ok);
        _formula_pos = _instance.formula.size();
        _nb_submitted_vars = _instance.nbVars;
        auto& stream = _stream_wrapper->getStream();
        while (!_interrupt && stream.isNonblockingSolvePending()) usleep(100);
        if (_interrupt) return {RESULT_UNKNOWN, {}};
        return stream.getNonblockingSolveResult();
    }

    void processSolveResult(int resultCode, const std::vector<int>& solution) {
        if (resultCode == RESULT_SAT) {
            const size_t globalCost = _global_instance.getCostOfModel(solution);
            if (globalCost < _best_global_cost) {
                std::lock_guard<std::mutex> lock(_best_global_mutex);
                _best_global_solution = solution;
                _best_global_solution.resize(_global_instance.nbVars+1);
                _best_global_cost = globalCost;
            }
            LOG(V4_VVER, "CG: SAT, cost %lu\n", globalCost);

            if (_params.maxSatCoreGuidedStratification() && hasObjectiveTermsBelow(_strat_level)) {
                _strat_level = nextStratificationLevel(_strat_level);
                LOG(V2_INFO, "CG: Stratification level lowered to %lu\n", _strat_level);
            }
        } else if (resultCode == RESULT_UNSAT) {
            const size_t weight = processCore(solution);
            _encoded_cost += weight;
            _instance.encodedCost += weight;
            _cores.push_back({solution, weight});
            _core_size_sum += solution.size();
            _core_size_count++;
            LOG(V4_VVER, "CG: UNSAT, core size %lu\n", solution.size());
        }

        bool needReformulation = false;
        const int heuristic = _params.maxSatCoreGuidedHeuristic();
        if (heuristic == 1) { // every core
            needReformulation = resultCode == RESULT_UNSAT;
        } else if (heuristic == 2) { // every WCE round
            needReformulation = resultCode == RESULT_SAT;
        } else if (heuristic == 3) { // gap improvement
            const size_t lb = _global_lower_bound, ub = _global_upper_bound;
            const size_t gap = ub > lb ? ub - lb : 0;
            needReformulation = _encoded_cost > _last_reformulated_at + 0.01 * _params.maxSatCoreGuidedThreshold() * gap;
        } else if (heuristic == 4) { // constant time
            const auto now = std::chrono::steady_clock::now();
            const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - _last_reformulation_time).count();
            if (elapsed > _params.maxSatCoreGuidedThreshold()) {
                _last_reformulation_time = now;
                needReformulation = true;
            }
        } // 0 = never (plain core-guided search)

        if (resultCode == RESULT_SAT || needReformulation) {
            relaxCores();
        }
        if (_params.maxSatCoreGuidedHardening()) {
            hardenObjective();
        } 
        if (needReformulation) {
            saveReformulatedInstance();
        }
    }

    std::vector<int> chooseAssumptions() {
        if (!_params.maxSatCoreGuidedStratification()) {
            _strat_level = 1; // assume everything
        } else if (_strat_level == ULONG_MAX || !hasObjectiveTermsAtOrAbove(_strat_level)) {
            _strat_level = nextStratificationLevel(_strat_level);
            LOG(V2_INFO, "CG: Stratification level set to %lu\n", _strat_level);
        }
        std::vector<int> assumptions;
        for (const auto& term : _instance.objective) {
            if (term.factor >= _strat_level) {
                assumptions.push_back(-term.lit);
            }
        }
        return assumptions;
    }

    bool hasObjectiveTermsBelow(size_t level) const {
        for (const auto& term : _instance.objective) {
            if (term.factor > 0 && term.factor < level) {
                return true;
            }
        }
        return false;
    }

    bool hasObjectiveTermsAtOrAbove(size_t level) const {
        for (const auto& term : _instance.objective) {
            if (term.factor >= level) {
                return true;
            }
        }
        return false;
    }

    size_t nextStratificationLevel(size_t currentLevel) const {
        std::vector<size_t> weights; // distinct weights below the current level, in decreasing order
        size_t nbLitsTotal = 0, nbLitsCurrent = 0;
        for (const auto& term : _instance.objective) {
            if (term.factor == 0) continue;
            nbLitsTotal++;
            if (term.factor >= currentLevel) {
                nbLitsCurrent++;
            } else {
                weights.push_back(term.factor);
            }
        }
        if (weights.empty()) return 1;
        std::sort(weights.begin(), weights.end(), std::greater<size_t>());
        weights.erase(std::unique(weights.begin(), weights.end()), weights.end()); // remove duplicates

        const size_t minNewLits = std::max((size_t)1, (size_t)(STRAT_MIN_NEW_LITS_SHARE * nbLitsTotal));
        size_t nbLits = nbLitsCurrent;
        for (size_t i = 0; i < weights.size(); i++) {
            const size_t level = weights[i];
            for (const auto& term : _instance.objective) {
                if (term.factor == level) {
                    nbLits++;
                }
            }
            const size_t nbDistinct = i + 1;
            if (nbLits >= STRAT_DIVERSITY_ALPHA * nbDistinct && nbLits - nbLitsCurrent >= minNewLits) {
                return level;
            }
        }
        return weights.back();
    }

    void hardenObjective() {
        const size_t ub = std::min(_best_global_cost.load(), _global_upper_bound.load());
        if (ub == ULONG_MAX || ub < _encoded_cost) return;
        const size_t gap = ub - _encoded_cost;
        size_t nbHardenedNow = 0;
        std::vector<MaxSatInstance::ObjectiveTerm> kept;
        kept.reserve(_instance.objective.size());
        for (const auto& term : _instance.objective) {
            if (term.factor > gap) {
                _instance.formula.push_back(-term.lit);
                _instance.formula.push_back(0);
                _objective_sum -= term.factor;
                nbHardenedNow++;
            } else {
                kept.push_back(term);
            }
        }
        if (nbHardenedNow == 0) return;
        _nb_hardened += nbHardenedNow;
        _instance.objective.swap(kept);
        LOG(V2_INFO, "CG: Hardened %lu objective literals (gap %lu; %lu in total, %lu terms left)\n",
            nbHardenedNow, gap, _nb_hardened, _instance.objective.size());
    }

    size_t processCore(const std::vector<int>& lits) {
        size_t weight = ULONG_MAX;
        for (const int lit : lits) {
            for (const auto& term : _instance.objective) {
                if (lit == -term.lit) {
                    weight = std::min(weight, term.factor);
                }
            }
        }
        assert(weight != ULONG_MAX);
        for (const int lit : lits) {
            for (auto& term : _instance.objective) {
                if (lit == -term.lit) {
                    term.factor -= weight;
                    _objective_sum -= weight;
                    break;
                }
            }
        }
        return weight;
    }

    void relaxCoreNaive(const std::vector<int>& coreLits, size_t weight) {
        const int n = coreLits.size();
        std::vector<int> os(n-1);
        for (size_t i = 0; i < os.size(); i++) {
            os[i] = ++_instance.nbVars;
            _instance.objective.push_back({weight, os[i]});
            _objective_sum += weight;
        }
        for (int k = 2; k <= n; k++) {
            std::vector<int> bits(n, 0);
            std::fill(bits.begin(), bits.begin() + k, 1);
            do {
                for (int i = 0; i < n; ++i) {
                    if (bits[i]) _instance.formula.push_back(coreLits[i]);
                }
                _instance.formula.push_back(os[k-2]);
                _instance.formula.push_back(0);
            } while (std::prev_permutation(bits.begin(), bits.end()));
        }
    }

    static void staticAddLiteral(int lit, void* inst) {
        ((CoreGuidedSearch*) inst)->_instance.formula.push_back(lit);
    }

    void relaxCoreOLL(const std::vector<int>& coreLits, size_t weight) {
        const int n = coreLits.size();
        if (n < 2) return;

        RustSAT::DbTotalizer* enc = RustSAT::tot_new();
        for (const int lit : coreLits) RustSAT::tot_add(enc, -lit);

        uint32_t varsUsed = _instance.nbVars;
        RustSAT::tot_encode_ub(enc, 1, n-1, &varsUsed, staticAddLiteral, this);
        _instance.nbVars = varsUsed;

        for (int k = 2; k <= n; k++) {
            int relaxLit = 0;
            auto res = RustSAT::tot_enforce_ub(enc, k-1, &relaxLit);
            assert(res == RustSAT::MaybeError::Ok); (void) res;
            _instance.objective.push_back({weight, -relaxLit});
            _objective_sum += weight;
        }

        RustSAT::tot_drop(enc);
    }

    void relaxCorePMRES(const std::vector<int>& bs, size_t weight) {
        int N = bs.size();
        std::vector<int> os(N-1);
        std::vector<int> ds(N-1);
        for (int i = 0; i < N-1; i++) {
            os[i] = ++_instance.nbVars;
            ds[i] = ++_instance.nbVars;
            _instance.objective.push_back({weight, os[i]});
            _objective_sum += weight;
        }

        for (int i = 0; i < N-1; i++) {
            if (i != N-2) { // d1 <-> b2 v d2
                _instance.formula.push_back(-ds[i]);
                _instance.formula.push_back(-bs[i+1]); //polarity!
                _instance.formula.push_back(ds[i+1]);
                _instance.formula.push_back(0); // d1 -> b2 v d2
                _instance.formula.push_back(bs[i+1]); //polarity!
                _instance.formula.push_back(ds[i]);
                _instance.formula.push_back(0); // b2 -> d1
                _instance.formula.push_back(-ds[i+1]);
                _instance.formula.push_back(ds[i]);
                _instance.formula.push_back(0); // d2 -> d1
            } else { // d3 <-> b4
                _instance.formula.push_back(-ds[i]);
                _instance.formula.push_back(-bs[i+1]); //polarity!
                _instance.formula.push_back(0); // b3 -> d4
                _instance.formula.push_back(bs[i+1]); //polarity!
                _instance.formula.push_back(ds[i]);
                _instance.formula.push_back(0); // d4 -> b3
            }

            _instance.formula.push_back(bs[i]); //polarity!
            _instance.formula.push_back(-ds[i]);
            _instance.formula.push_back(os[i]);
            _instance.formula.push_back(0); // b1 ^ d1 -> o1
        }
    }

    void relaxCores() {
        // The naive relaxation emits a clause per subset of the core (2^N clauses)
        constexpr size_t MAX_CORE_SIZE_NAIVE = 16;
        const int relax = _params.maxSatCoreGuidedRelax();
        for (auto& [lits, weight] : _cores) {
            if (relax == 0) {
                assert(lits.size() <= MAX_CORE_SIZE_NAIVE);
                relaxCoreNaive(lits, weight);
            } else if (relax == 1) {
                relaxCoreOLL(lits, weight);
            } else {
                relaxCorePMRES(lits, weight);
            }
        }
        LOG(V2_INFO, "CG: Relaxed %lu cores\n", _cores.size());
        _cores.clear();

        std::vector<MaxSatInstance::ObjectiveTerm> kept;
        kept.reserve(_instance.objective.size());
        for (const auto& term : _instance.objective) {
            if (term.factor > 0) kept.push_back(term);
        }
        _instance.objective.swap(kept);

        LOG(V2_INFO, "CG: Formula size is now %lu, objective size is %lu and sum %lu. Avg core size has been %.2f\n",
            _instance.formula.size(), _instance.objective.size(), _objective_sum,
            (_core_size_count == 0 ? 0 : ((float)_core_size_sum / _core_size_count)));
    }

    void saveReformulatedInstance() {
        assert(_cores.empty());
        std::lock_guard<std::mutex> lock(_reformulated_instance_mutex);
        _last_reformulated_at = _encoded_cost;

        _reformulated_instance = std::make_unique<MaxSatInstance>(_instance.formula.data(), _instance.formula.size());
        _reformulated_instance->preprocessLayer = _instance.preprocessLayer;
        _reformulated_instance->nbFormulaLits = _reformulated_instance->formula.size();
        _reformulated_instance->nbVars = _instance.nbVars;
        _reformulated_instance->sumOfWeights = 0;
        tsl::robin_set<size_t> uniqueFactors;
        for (const auto& term : _instance.objective) {
            if (term.factor == 0) continue;
            _reformulated_instance->objective.push_back(term);
            _reformulated_instance->sumOfWeights += term.factor;
            uniqueFactors.insert(term.factor);
        }

        _reformulated_instance->nbUniqueWeights = uniqueFactors.size();
        std::sort(_reformulated_instance->objective.begin(), _reformulated_instance->objective.end(),
            [&](const MaxSatInstance::ObjectiveTerm& termLeft, const MaxSatInstance::ObjectiveTerm& termRight) {
            return termLeft.factor < termRight.factor;
        });

        _reformulated_instance->lowerBound = 0;
        _reformulated_instance->upperBound = _reformulated_instance->sumOfWeights;
        _reformulated_instance->encodedCost = _instance.encodedCost;
        _reformulated_instance->bestCost = ULONG_MAX;
        _reformulated_instance->intervalSearch = std::make_unique<IntervalSearch>(_params.maxSatIntervalSkew());
        _new_reformulated_available = true;
    }
};
