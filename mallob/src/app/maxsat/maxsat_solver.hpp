
#pragma once

#include "app/maxsat/maxsat_instance.hpp"
#include "app/maxsat/maxsat_search_procedure.hpp"
#include "app/maxsat/parse/maxsat_reader.hpp"
#include "app/maxsat/solution_writer.hpp"
#include "app/maxsat/core_guided_search.hpp"
#include "app/sat/data/definitions.hpp"
#include "app/sat/job/sat_constants.h"
#include "app/sat/sharing/buffer/buffer_reader.hpp"
#include "app/maxsat/buffer_variable_filter.hpp"
#include "comm/msg_queue/message_subscription.hpp"
#include "util/sys/threading.hpp"
#include "comm/msgtags.h"
#include "comm/mympi.hpp"
#include "core/dtask_tracker.hpp"
#include "data/job_description.hpp"
#include "data/job_result.hpp"
#include "data/job_transfer.hpp"
#include "interface/api/api_connector.hpp"
#include <algorithm>
#include <cctype>
#include <climits>
#include <list>
#include <map>
#include <set>
#include <memory>
#include <chrono>
#include <unistd.h>
#include "robin_map.h"
#include "robin_set.h"
#include "util/logger.hpp"
#include "util/sys/terminator.hpp"
#include "util/params.hpp"
#include "util/sys/watchdog.hpp"
#if MALLOB_USE_MAXPRE == 1
#include "parse/static_maxsat_parser_store.hpp"
#endif

// A MaxSAT solving approach based on solution improving search, i.e., 
// a sequence of SAT calls which impose varying restrictions on admissible
// values of our objective function. This solver is meant to be executed
// within a Mallob *client* process, so that it does not need to take
// a worker process exclusively. The solver submits streams of incremental
// SAT jobs to Mallob.  
class MaxSatSolver {

private:
    const Parameters _params; // configuration, cmd line arguments
    APIConnector& _api; // for submitting jobs to Mallob
    JobDescription& _desc; // contains our instance to solve and all metadata

    std::unique_ptr<MaxSatInstance> _instance; // the problem instance we're solving

    MaxSatSearchProcedure::EncodingStrategy _encoding_strat;
    std::vector<int> _shared_lits_to_add;

    float _start_time = -1;

    struct InstanceUpdate {
        std::vector<int> formula;
        std::vector<std::pair<uint64_t, int>> objective;
        int nbVars {0};
        int nbReadClauses {0};
        int preprocessLayer {0};
        unsigned long lowerBound;
        unsigned long upperBound;
        void prepareForNext(unsigned long lowerBound, unsigned long upperBound) {
            formula.clear();
            objective.clear();
            nbVars = 0;
            nbReadClauses = 0;
            this->lowerBound = lowerBound;
            this->upperBound = upperBound;
            preprocessLayer++;
        }
    } _instance_update;
    struct UpdateResult {
        bool boundsImproved {false};
        bool instanceImproved {false};
        bool error {false};
    } _update_result;
    bool _maxpre_run_done {false};
    std::future<void> _fut_instance_update;
    std::atomic_long _maxpre_tid;

    DTaskTracker _dtask_tracker;

    std::list<std::unique_ptr<MaxSatSearchProcedure>> searches;

    bool _cross_sharing {false};
    // Effective -maxsat-cg-share-vars level (2 is reduced to 1 if searchers can be re-targeted)
    int _share_vars {1};
    // Cross-sharing groups of the current preprocessing layer -> max. variable shared by their jobs
    tsl::robin_map<int, int> _cross_sharing_var_bounds;
    int _cross_sharing_cg_group {-1};
    // Clauses which the roots of our jobs send to us (MSG_SEND_APP_DATA_TO_CLIENT_JOB). The
    // subscription is registered once by the main thread (which constructs client-side programs)
    // and never cleared: this object is deleted by another thread while the main thread keeps
    // dispatching messages, so it must not own a subscription itself.
    struct IncomingClauses {
        Mutex mtx;
        std::list<JobMessage> msgs;
        MessageSubscription* sub {nullptr};
    };
    static IncomingClauses& incomingClauses() {
        static IncomingClauses* s = new IncomingClauses(); // never deleted
        return *s;
    }
    static void subscribeToIncomingClauses() {
        auto& s = incomingClauses();
        auto lock = s.mtx.getLock();
        s.msgs.clear(); // left over from a previous client-side program
        if (s.sub) return;
        s.sub = new MessageSubscription(MSG_SEND_APP_DATA_TO_CLIENT_JOB, MessageQueue::MsgCallback([](MessageHandle& h) {
            auto& s = incomingClauses();
            auto lock = s.mtx.getLock();
            s.msgs.push_back(Serializable::get<JobMessage>(h.getRecvData()));
            // Only the most recent buffers are kept if they are not fetched in time
            while (s.msgs.size() > 1024) s.msgs.pop_front();
        }));
    }
    static std::list<JobMessage> fetchIncomingClauses() {
        auto& s = incomingClauses();
        std::list<JobMessage> out;
        auto lock = s.mtx.getLock();
        out.swap(s.msgs);
        return out;
    }

    struct CrossSharingStats {
        size_t nbBuffers {0};
        size_t nbClauses {0};
        size_t nbForwardedToSearchers {0};
        size_t nbForwardedToCoreGuided {0};
        size_t nbBlocked {0};
        size_t nbTooLong {0};
        size_t nbDroppedBuffers {0};
        size_t nbDeferredFlushedClauses {0};
    } _cross_sharing_stats;

public:
    // Initializes the solver instance and parses the description's formula.
    MaxSatSolver(const Parameters& params, APIConnector& api, JobDescription& desc) :
        _params(params), _api(api), _desc(desc), _dtask_tracker(_params) {

        LOG(V2_INFO, "Mallob client-side MaxSAT solver, by Jeremias Berg & Dominik Schreiber\n");

        parseFormula();
        pickEncodingStrategy();

        // Clause IDs / signatures (proofs, on-the-fly checking) are not valid across jobs
        _cross_sharing = _params.maxSatCoreGuided() && _params.crossJobCommunication() && _params.maxSatCoreGuidedCrossGroup()
            && !_params.proofOutputFile.isSet() && !_params.onTheFlyChecking() && !_params.palRup();
        _share_vars = _params.maxSatCoreGuidedShareVars();
        if (_cross_sharing) {
            LOG(V2_INFO, "MAXSAT sharing clauses over %s variables across searchers, max. length %i\n",
                _share_vars >= 1 ? "formula" : "original", _params.maxSatCoreGuidedShareMaxLen());
            subscribeToIncomingClauses();
        }
    }
    MaxSatSolver(MaxSatSolver&& other) = delete;
    ~MaxSatSolver() {
#if MALLOB_USE_MAXPRE == 1
        // join with background MaxPRE preprocessor 
        if (_fut_instance_update.valid()) {
            while (_maxpre_tid == 0) {usleep(1000);}
            Watchdog watchdog(_params.watchdog(), 1000, true, [tid = _maxpre_tid.load()]() {Process::writeTrace(tid);});
            watchdog.setAbortPeriod(15'000);
            int jobId = _desc.getId();
            LOG(V2_INFO, "MAXSAT interrupt MaxPRE of #%i asynchronously\n", jobId);
            StaticMaxSatParserStore::get(jobId)->interruptAsynchronously();
            _fut_instance_update.get();
            LOG(V2_INFO, "MAXSAT MaxPRE stopped\n");
        }
        // delete MaxPRE preprocessor
        StaticMaxSatParserStore::erase(_desc.getId());
#endif
    }

    // Perform exact MaxSAT solving and return an according result.
    JobResult solve(int updateLayer = 0) {
        _instance->encodedCost = 0;
        // Cross-sharing groups of previous preprocessing layers use different variables
        _cross_sharing_var_bounds.clear();
        _cross_sharing_cg_group = -1;
        // holds all active streams of Mallob jobs and allows interacting with them
        std::shared_ptr<SolutionWriter> writer;
        if (_params.maxSatSolutionFile.isSet())
            writer.reset(new SolutionWriter(_instance->nbVars, _params.maxSatSolutionFile(), _params.compressModels()));

        if (_start_time < 0) _start_time = Timer::elapsedSeconds();

        // Template for the result we will return in the end
        JobResult r;
        r.id = _desc.getId();
        r.revision = 0;
        r.result = RESULT_UNKNOWN;

        // Just for debugging
        _instance->print(updateLayer);

        _maxpre_run_done = false;
#if MALLOB_USE_MAXPRE == 1
        auto parser = StaticMaxSatParserStore::get(_desc.getId());
        // Conditions for running a concurrent preprocessing:
        // * within max. number of preprocessing iterations
        // * non-zero timeout specified for "post" MaxPRE runs
        // * if we try the same techniques as in the initial parsing,
        //   the last preprocessing must have been interrupted
        if (updateLayer < 10 && _params.maxPreTimeoutPost() > 0
            && (_params.maxPreTechniques() != _params.maxPreTechniquesPost()
                || parser->lastCallInterrupted())) {
            launchImprovingMaxPreRun(updateLayer);
        }
#endif

        std::list<std::unique_ptr<MaxSatInstance>> reformulatedInstances;
        std::unique_ptr<CoreGuidedSearch> coreGuided;

        if (_params.maxSatCoreGuided()) {
            std::string cgGroup;
            int cgShareBound = -1;
            if (_cross_sharing) {
                cgGroup = "consistent-logic-" + std::to_string(updateLayer) + "-cg";
                cgShareBound = _share_vars >= 1 ? -1 : (int) _instance->nbVars;
                _cross_sharing_cg_group = registerCrossSharingGroup(cgGroup, cgShareBound);
            }
            coreGuided = std::make_unique<CoreGuidedSearch>(_params, _api, _desc, _dtask_tracker, *_instance,
                cgGroup, cgShareBound, _cross_sharing);
            if (coreGuided->hardClausesUnsat()) {
                LOG(V2_INFO, "MAXSAT Problem is utterly unsatisfiable\n");
                r.result = RESULT_UNSAT;
                return r;
            }
            if (!coreGuided->hasSolution()) {
                LOG(V1_WARN, "[WARN] MAXSAT Initial core-guided SAT call did not yield a model\n");
                return r;
            }
            if (coreGuided->getBestGlobalCost() < _instance->bestCost) {
                _instance->bestCost = coreGuided->getBestGlobalCost();
                _instance->bestSolution = coreGuided->getBestGlobalSolution();
                _instance->bestSolutionPreprocessLayer = _instance->preprocessLayer;
                if (writer) writer->appendSolution(_instance->bestCost, _instance->bestSolution);
                reconstructSolutionToOriginalProblem(true);
            }
            LOG(V2_INFO, "CG: BC=%lu (initial)\n", _instance->bestCost);
            if (_instance->objective.empty() || _instance->lowerBound == _instance->bestCost) {
                r.result = RESULT_OPTIMUM_FOUND;
                r.setSolution(reconstructSolutionToOriginalProblem(false));
                LOG(V2_INFO, "MAXSAT OPTIMAL COST %lu\n", _instance->bestCost);
                Logger::getMainInstance().flush();
                return r;
            }
            coreGuided->run();
        } else { // pure solution-improving search
            size_t nbSearchers = std::min((size_t)_params.maxSatNumSearchers(), (_instance->upperBound - _instance->lowerBound) + 1);
            const int nbWorkers = _params.numWorkers() == -1 ? MyMpi::size(MPI_COMM_WORLD) : _params.numWorkers();
            for (int i = 0; i < nbSearchers; i++) {
                // Check if we have enough workers in the system for another job stream
                if (nbWorkers <= searches.size()) {
                    LOG(V1_WARN, "MAXSAT [WARN] Truncating number of parallel search strategies to %i due to lack of workers\n",
                        nbWorkers);
                    break;
                }
                // Initialize search procedure
                searches.emplace_back(initializeSearchProcedure('d', i, *_instance));
                searches.back()->setDescriptionLabelForNextCall("base-formula-" + std::to_string(updateLayer));

                // While everybody uses their own encoder, we can put all of them in the same cross-sharing group
                // due to the consistent naming of variables across all encoders.
                searches.back()->setGroupId("consistent-logic-" + std::to_string(updateLayer) /*, 1, _instance->nbVars*/);
                if (writer) searches.back()->setSolutionWriter(writer);
            }
            assert(!searches.empty());

            // In some cases, it makes sense to first perform a solving attempt without constraints.
            const bool noSolutionPresent = _instance->bestCost == ULONG_MAX;
            const bool firstSolveWithoutBounds = _encoding_strat == MaxSatSearchProcedure::VIRTUAL
                || _instance->objective.empty() || noSolutionPresent;
            if (firstSolveWithoutBounds) {
                // Initial SAT call: just solve the hard clauses.
                // We just use the first specified search strategy for this task.
                MaxSatSearchProcedure* search = searches.front().get();
                // Only for this initial solve call, we don't need to enforce a bound first.
                int resultCode = search->solveBlocking(); // solve and wait for a result
                if (resultCode == RESULT_UNSAT) {
                    // UNSAT in the initial call
                    LOG(V2_INFO, "MAXSAT Problem is utterly unsatisfiable\n");
                    // Return an UNSAT result.
                    r.result = RESULT_UNSAT;
                    return r;
                }
                if (resultCode != RESULT_SAT) {
                    // UNKNOWN or something else - an error in this case since we didn't cancel the job
                    LOG(V1_WARN, "[WARN] MAXSAT Unexpected result code %i\n", resultCode);
                    return r;
                }
                // Initial formula is SATisfiable.
                LOG(V2_INFO, "MAXSAT Initial model has cost %lu\n", _instance->bestCost);
                LOG(V2_INFO, "CG: BC=%lu (initial)\n", _instance->bestCost); // Same output format!
            }

            if (_instance->objective.empty() || _encoding_strat == MaxSatSearchProcedure::VIRTUAL
                || _instance->lowerBound == _instance->bestCost) {
                // the solution is already proven optimal
                r.result = RESULT_OPTIMUM_FOUND;
                r.setSolution(reconstructSolutionToOriginalProblem(false));
                LOG(V2_INFO, "MAXSAT OPTIMAL COST %lu\n", _instance->bestCost);
                Logger::getMainInstance().flush();
                return r;
            } else if (firstSolveWithoutBounds) {
                // Recount the solution cost to get the most accurate possible bound
                (void) reconstructSolutionToOriginalProblem(true);
            }

            // Run the initial formula revision through ALL searches, so that everyone has the same one.
            if (searches.size() > 1) for (auto& search : searches) {
                if (firstSolveWithoutBounds && search == searches.front())
                    continue; // this search has already been run once
                search->solveNonblocking();
                search->interrupt();
            }

            // Initialize interval search if needed
            if (_instance->intervalSearch) {
                // As the "max cost to test", use either the best known upper bound or,
                // if we have a "constructive" upper bound, the best known cost minus one
                _instance->intervalSearch->init(_instance->lowerBound,
                    std::min(_instance->upperBound, _instance->bestCost-1));
            }
        }

        // Main loop for solution improving search.
        std::list<std::unique_ptr<MaxSatSearchProcedure>> searchesToFinalize;
        bool changeSinceLastFocus = true;
        float timeOfLastChange = Timer::elapsedSeconds();

        bool firstLaunched = false;

        const bool shareBounds = _params.maxSatCoreGuidedShareBounds();
        const bool cgPortfolio = coreGuided && !shareBounds;
        bool portfolioProved = false;
        auto updatePortfolioProved = [&]() {
            if (!cgPortfolio || portfolioProved || !coreGuided) return;
            const size_t cgBest = coreGuided->getBestGlobalCost();
            const bool cgProved = cgBest < ULONG_MAX && coreGuided->getEncodedCost() >= cgBest;
            bool sisProved = false;
            for (auto& inst : reformulatedInstances) {
                sisProved |= inst->bestCost < ULONG_MAX && inst->lowerBound >= inst->bestCost;
            }
            if (cgProved || sisProved) {
                LOG(V2_INFO, "CG: portfolio optimum proven by %s\n", cgProved ? "core-guided search" : "SIS");
                portfolioProved = true;
            }
        };
        auto keepRunning = [&]() {
            if (isTimeoutHit()) return false;
            if (cgPortfolio) return !portfolioProved;
            return _instance->lowerBound < _instance->bestCost;
        };
        while (keepRunning()) {
            if (_params.maxSatCoreGuided()) {
                // Handle new reformulated instance
                if (coreGuided->hasNewReformulatedInstance()) {
                    reformulatedInstances.push_back(coreGuided->getReformulatedInstance());
                    auto& newInstance = *reformulatedInstances.back();
                    newInstance.intervalSearch->init(newInstance.lowerBound, std::min(newInstance.upperBound, newInstance.bestCost-1));
                    const auto encStrat = encodingStrategyFor(newInstance);

                    bool launched = false;
                    const int launches = firstLaunched ? _params.maxSatCoreGuidedLaunches() : _params.maxSatCoreGuidedFirstLaunches();
                    for (int i = 0; i < launches; i++) {
                        if (searches.size() < _params.maxSatNumSearchers()) {
                            LOG(V2_INFO, "CG: Starting new SIS search at encoded cost %lu\n", newInstance.encodedCost);
                            searches.emplace_back(initializeSearchProcedure('d', i, newInstance));
                            searches.back()->setDescriptionLabelForNextCall("formula-" + std::to_string(updateLayer) + "-" + std::to_string(newInstance.encodedCost) + "-" + std::to_string(i));
                            const std::string group = "consistent-logic-" + std::to_string(updateLayer) + "-"
                                + std::to_string(newInstance.encodedCost) + "-" + std::to_string(reformulatedInstances.size());
                            const int shareBound = _share_vars >= 1 ?
                                newInstance.sharedVarBound() : (int) _instance->nbVars;
                            searches.back()->setGroupId(group, 1, shareBound, _cross_sharing);
                            if (_cross_sharing) {
                                registerCrossSharingGroup(group, shareBound);
                            }
                            if (writer) {
                                searches.back()->setSolutionWriter(writer);
                            }
                            launched = true;
                            firstLaunched = true;
                        } else {
                            break;
                        }
                    }
                    std::vector<int>().swap(newInstance.formula);
                    if (!launched) reformulatedInstances.pop_back();
                }

                if (shareBounds) {
                    applyCoreGuidedResults(*coreGuided, writer.get());
                }
                else {
                    applyCoreGuidedResults(*coreGuided, writer.get(), false);
                    updatePortfolioProved();
                }

                for (auto& reformulatedInstance : reformulatedInstances) { // first update global state
                    // local => global upper bound
                    size_t alt = reformulatedInstance->upperBound + reformulatedInstance->encodedCost;
                    if (alt < _instance->upperBound) {
                        LOG(V2_INFO, "CG: UB=%lu (REFORMULATED %lu)\n", alt, reformulatedInstance->encodedCost);
                        _instance->upperBound = alt;
                    }

                    // local => global lower bound
                    alt = reformulatedInstance->lowerBound + reformulatedInstance->encodedCost;
                    if (alt > _instance->lowerBound) {
                        LOG(V2_INFO, "CG: LB=%lu (REFORMULATED %lu)\n", alt, reformulatedInstance->encodedCost);
                        _instance->lowerBound = alt;
                    }

                    // local solution => global solution
                    if (reformulatedInstance->bestCost != ULONG_MAX
                            && reformulatedInstance->bestCost + reformulatedInstance->encodedCost < _instance->bestCost) {
                        alt = _instance->getCostOfModel(reformulatedInstance->bestSolution);
                        assert(alt <= reformulatedInstance->bestCost + reformulatedInstance->encodedCost);
                        if (alt < _instance->bestCost) {
                            LOG(V2_INFO, "CG: BC=%lu (REFORMULATED %lu)\n", alt, reformulatedInstance->encodedCost);
                            _instance->bestCost = alt;
                            _instance->upperBound = std::min(_instance->upperBound, alt);
                            _instance->bestSolution = reformulatedInstance->bestSolution;
                            _instance->bestSolution.resize(_instance->nbVars+1);
                            _instance->bestSolutionPreprocessLayer = _instance->preprocessLayer;
                            if (writer) { 
                                writer->appendSolution(alt, _instance->bestSolution);
                            }
                        }
                    }

                    // Normally local lb => global not possible, but tight bounds optimal
                    if (reformulatedInstance->lowerBound == reformulatedInstance->upperBound) {
                        _instance->lowerBound = std::max(_instance->lowerBound, reformulatedInstance->lowerBound + reformulatedInstance->encodedCost);
                        _instance->upperBound = std::min(_instance->upperBound, reformulatedInstance->upperBound + reformulatedInstance->encodedCost);
                    }
                }

                if (shareBounds) {
                    for (auto& reformulatedInstance : reformulatedInstances) {
                        const size_t enc = reformulatedInstance->encodedCost;
                        if (_instance->upperBound < enc) continue; // this instance cannot improve anything anymore

                        // global => local lower bound
                        size_t alt = _instance->lowerBound > enc ? _instance->lowerBound - enc : 0;
                        if (alt > reformulatedInstance->lowerBound) {
                            LOG(V3_VERB, "CG: local LB=%lu (global for SIS %lu)\n", alt, enc);
                            reformulatedInstance->lowerBound = alt;
                            reformulatedInstance->intervalSearch->stopTestingAndUpdateLower(alt-1); // UNSAT @ alt-1
                        }

                        // global => local upper bound
                        alt = _instance->upperBound - enc;
                        if (alt < reformulatedInstance->upperBound) {
                            LOG(V3_VERB, "CG: local UB=%lu (global for SIS %lu)\n", alt, enc);
                            reformulatedInstance->upperBound = alt;
                            reformulatedInstance->intervalSearch->stopTestingAndUpdateUpper(ULONG_MAX, alt+1); // SAT @ alt+1
                        }

                        // global => local best cost
                        alt = _instance->bestCost - enc;
                        if (alt < reformulatedInstance->bestCost) {
                            LOG(V3_VERB, "CG: local BC=%lu (global for SIS %lu)\n", alt, enc);
                            reformulatedInstance->bestCost = alt;
                            reformulatedInstance->intervalSearch->stopTestingAndUpdateUpper(ULONG_MAX, alt); // SAT @ alt
                        }
                    }

                    coreGuided->setGlobalBounds(_instance->lowerBound, _instance->upperBound);
                }
            }

            // Loop over all search strategies
            bool change = false;
            bool stagnation = false;
            for (auto it = searches.begin(); it != searches.end(); ) {
                auto& search = *it;
                // In a solve call right now?
                if (!search->isIdle() && !search->isEncoding()) {
                    if (!search->isNonblockingSolvePending()) {
                        // Current solving procedure has finished:
                        // apply the result to the MaxSAT instance
                        (void) search->processNonblockingSolveResult();
                        change = true;
                        if (_instance->lowerBound >= _instance->bestCost)
                            break;
                    } else if (search->isSolvingAttemptObsolete()) {
                        // The current bounds have made this solve call obsolete:
                        // interrupt it.
                        search->interrupt();
                        change = true;
                    }
                }
                // No solving procedure ongoing nor pending?
                if (search->isIdle()) {
                    change = true;
                    // Compute and enforce the next bound for this strategy
                    bool goOn = search->enforceNextBound();
                    if (!goOn) {
                        // This search procedure does not want to continue: stop and remove it.
                        // But make sure not to delete the only remaining search this way.
                        if (searches.size() == 1) {
                            if (_params.maxSatCoreGuided()) { // just reset the interval search
                                LOG(V2_INFO, "CG: Preventing stagnation (reiniting intervalSearch)\n");
                                for (auto& reformulatedInstance : reformulatedInstances) {
                                    if (reformulatedInstance->lowerBound == reformulatedInstance->upperBound) {
                                        LOG(V2_INFO, "CG: Optimal solution found, good stagnation\n");
                                        _instance->lowerBound = std::max(_instance->lowerBound, reformulatedInstance->lowerBound + reformulatedInstance->encodedCost);
                                        _instance->upperBound = std::min(_instance->upperBound, reformulatedInstance->upperBound + reformulatedInstance->encodedCost);
                                        break;
                                    }
                                    reformulatedInstance->intervalSearch->init(reformulatedInstance->lowerBound, std::min(reformulatedInstance->upperBound, reformulatedInstance->bestCost-1));
                                }
                                if (search->enforceNextBound()) {
                                    LOG(V2_INFO, "CG: Succesfully prevented stagnation\n");
                                    continue;
                                } else {
                                    LOG(V2_INFO, "CG: Failed to prevent stagnation\n");
                                }
                            }
                            stagnation = true;
                            break;
                        }
                        LOG(V2_INFO, "CG: Finalizing SIS %lu\n", search->getEncodedCost());
                        searchesToFinalize.emplace_back();
                        std::swap(search, searchesToFinalize.back());
                        it = searches.erase(it);
                        continue;
                    }
                }
                if (search->isDoneEncoding()) {
                    // Launch a SAT job
                    search->solveNonblocking();
                    change = true;
                }
                ++it;
            }
            
            if (stagnation) break;
            if (!cgPortfolio && _instance->lowerBound >= _instance->bestCost) {
                break;
            }

            if (_cross_sharing) {
                for (auto& msg : fetchIncomingClauses()) {
                    handleIncomingSharedClauses(msg, coreGuided.get());
                }
                for (auto& search : searches) {
                    _cross_sharing_stats.nbDeferredFlushedClauses += search->tryFlushPendingAsyncClauses();
                }
            }
            // Wait a bit if nothing changed
            if (change) {
                changeSinceLastFocus = true;
                timeOfLastChange = Timer::elapsedSeconds();
            } else {
                usleep(1000); // 1 ms
                // SIS-only focusing: cancel the searcher at the lowest bound after a period of no change
                if (!_params.maxSatCoreGuided()
                        && _params.maxSatFocusPeriod() > 0 && Timer::elapsedSeconds() - timeOfLastChange > _params.maxSatFocusPeriod()
                        && searches.size() > _params.maxSatFocusMin() && changeSinceLastFocus) {
                    MaxSatSearchProcedure* lowest {nullptr};
                    for (auto& search : searches) {
                        if (search->isNonblockingSolvePending() &&
                            (!lowest || search->getCurrentBound() < lowest->getCurrentBound())) {
                            lowest = search.get();
                        }
                    }
                    if (lowest) {
                        LOG(V2_INFO, "MAXSAT focus: cancel search at bound %lu\n", lowest->getCurrentBound());
                        lowest->interrupt(true);
                        // make sure that some time elapses AND some change was observed (interrupt!)
                        // before allowing for the next focusing
                        changeSinceLastFocus = false;
                        timeOfLastChange = Timer::elapsedSeconds();
                    }
                }
            }

            // delete old searches where possible
            tryDeleteOldSearches(searchesToFinalize);

#if MALLOB_USE_MAXPRE == 1
            // concurrent improving preprocessing run done?
            if (_maxpre_run_done) {
                _maxpre_run_done = false;
                _fut_instance_update.get();
                _maxpre_tid = 0;
                LOG(V2_INFO, "MAXSAT processing MaxPRE result\n");

                // Did the preprocessor find improved bounds?
                if (_update_result.boundsImproved) {
                    // update bounds with preprocessing results
                    const bool lowerImproved = _instance_update.lowerBound > _instance->lowerBound;
                    _instance->lowerBound = std::max(_instance_update.lowerBound, _instance->lowerBound);
                    const bool upperImproved = _instance_update.upperBound < _instance->upperBound;
                    _instance->upperBound = std::min(_instance_update.upperBound, _instance->upperBound);
                    LOG(V2_INFO, "MAXSAT improved bounds found by MaxPRE - new bounds: (%lu,%lu)\n",
                        _instance->lowerBound, _instance->upperBound);
                    if (lowerImproved) _instance->intervalSearch->stopTestingAndUpdateLower(_instance->lowerBound);
                    if (upperImproved) {
                        // The new upper bound is not "constructive", so we should add 1
                        // to get the hypothetical "best known cost" for interval search
                        _instance->intervalSearch->stopTestingAndUpdateUpper(ULONG_MAX, _instance->upperBound+1);
                    }
                }

                // Did the preprocessor improve the instance itself to a notable degree?
                if (_update_result.instanceImproved) {
                    // cleanup (has to happen before update)
                    LOG(V2_INFO, "MAXSAT improvement found by MaxPRE: restart searches\n");
                    tryStopAllSearches(searches);
                    if (!isTimeoutHit()) {
                        for (auto& search : searches) searchesToFinalize.push_back(std::move(search));
                        searches.clear();
                        while (!searchesToFinalize.empty()) tryDeleteOldSearches(searchesToFinalize);
                        // Stop the core-guided search before the instance it references is replaced
                        coreGuided.reset();
                        // update
                        updateInstance(_instance_update); // nukes and rewrites instance
                        // try again on updated instance
                        // NOTE: may call launchImprovingMaxSatRun internally
                        return solve(updateLayer+1);
                    }
                } else if (!_update_result.error && updateLayer < 10 && StaticMaxSatParserStore::get(_desc.getId())->lastCallInterrupted()) {
                    // not run until completion yet: retry concurrent preprocessing with higher limit
                    updateLayer++;
                    launchImprovingMaxPreRun(updateLayer);
                }
            }
#endif
        }
        bool cgProvedFinal = false;
        updatePortfolioProved(); // the loop may have ended right after a component proved optimality
        if (coreGuided) {
            coreGuided->stop();
            const size_t cgBest = coreGuided->getBestGlobalCost();
            cgProvedFinal = cgBest < ULONG_MAX && coreGuided->getEncodedCost() >= cgBest;
            applyCoreGuidedResults(*coreGuided, writer.get(), shareBounds || cgProvedFinal);
            coreGuided.reset();
        }

        LOG(V4_VVER, "MAXSAT trying to stop all searches ...\n");
        tryStopAllSearches(searches);

        // Did we find *some* solution?
        if (_instance->bestCost < ULONG_MAX) {
            r.result = RESULT_SAT;
        }
        if (_instance->lowerBound >= _instance->upperBound && (!cgPortfolio || portfolioProved || cgProvedFinal)) {
            // -- yes
            assert(_instance->lowerBound == _instance->upperBound);
            // Do we have an *optimal* solution?
            if (_instance->bestCost == _instance->upperBound) {
                // -- yes
                r.result = RESULT_OPTIMUM_FOUND;
            } else if (searches.empty()) {
                LOG(V2_INFO, "MAXSAT tight bounds (%lu) known but no solution of that cost and no searcher left\n",
                    _instance->upperBound);
            } else if (!isTimeoutHit()) {
                // -- no: tight bounds are known, but we do not have a corresponding solution yet.
                // Make one more SAT call to find such a solution.
                LOG(V2_INFO, "MAXSAT final SAT call to find solution of optimal cost %lu ...\n", _instance->upperBound);
                auto& search = searches.front();
                bool ok = search->enforceNextBound(_instance->upperBound - search->getEncodedCost());
                assert(ok); (void) ok;
                while (!search->isDoneEncoding()) usleep(1000);
                int resultCode = search->solveBlocking(); // could still be cancelled
                if (resultCode == RESULT_SAT) {
                    // The found model has (local cost + encoded cost) <= upper bound == lower bound, o its exact cost must be the optimum.
                    const size_t cost = _instance->getCostOfModel(search->getInstance().bestSolution);
                    assert(cost == _instance->upperBound);
                    LOG(V2_INFO, "CG: BC=%lu (REFORMULATED %lu)\n", cost, search->getEncodedCost());
                    _instance->bestCost = cost;
                    _instance->bestSolution = search->getInstance().bestSolution;
                    _instance->bestSolution.resize(_instance->nbVars+1);
                    _instance->bestSolutionPreprocessLayer = _instance->preprocessLayer;
                    if (writer) writer->appendSolution(cost, _instance->bestSolution);
                    r.result = RESULT_OPTIMUM_FOUND;
                }
                LOG(V4_VVER, "MAXSAT once again trying to stop all searches ...\n");
                tryStopAllSearches(searches);
            }
        }
        logCrossSharingStats();

        // Report the found solution.
        if (_instance->bestCost < ULONG_MAX) {
            r.setSolution(reconstructSolutionToOriginalProblem(r.result != RESULT_OPTIMUM_FOUND));
            LOG(V2_INFO, "MAXSAT %s COST %lu\n", r.result == RESULT_OPTIMUM_FOUND ? "OPTIMAL" : "BEST FOUND", _instance->bestCost);
            if (r.result == RESULT_OPTIMUM_FOUND && writer) writer->concludeOptimal();
            Logger::getMainInstance().flush();
        }

        // Clean up all searches with their (incremental) Mallob jobs
        LOG(V2_INFO, "MAXSAT finalizing all searches ...\n");
        while (!searchesToFinalize.empty()) tryDeleteOldSearches(searchesToFinalize);

        // Now all searches can be cleaned up by leaving this method
        LOG(V2_INFO, "MAXSAT exiting\n");
        searches.clear();
        return r;
    }

private:
    // Parses the formula contained in _desc and initializes _instance accordingly.
    void parseFormula() {

        // Fetch serialized WCNF description
        const int* fPtr = _desc.getFormulaPayload(0);
        const size_t fSize = _desc.getFormulaPayloadSize(0);

        // Traverse the objective function from back to front until you find the beginning
        assert(fSize >= 1);
        size_t pos = fSize;
        pos -= 2;
        unsigned long ub = * (unsigned long*) (fPtr + pos);
        pos -= 2;
        unsigned long lb = * (unsigned long*) (fPtr + pos);
        pos--;
        const int nbObjectiveTerms = fPtr[pos];
        pos -= 3*nbObjectiveTerms;
        LOG(V2_INFO, "MAXSAT lb=%lu ub=%lu o=%i\n", lb, ub, nbObjectiveTerms);
        Logger::getMainInstance().flush();
        assert(nbObjectiveTerms >= 0);
        pos--;
        assert(fPtr[pos] == 0);
        // pos now points at the separation zero right before the objective
        // hard clauses end at the separation zero to the objective
        _instance.reset(new MaxSatInstance(fPtr, pos));
        _instance->lowerBound = lb;
        _instance->upperBound = ub;

        // Now actually parse the objective function
        ++pos;
        tsl::robin_set<size_t> uniqueFactors;
        while (_instance->objective.size() < nbObjectiveTerms) {
            size_t factor = * (size_t*) (fPtr+pos);
            // MaxPRE already flips the literals' polarity
#if MALLOB_USE_MAXPRE == 1
            int lit = (_params.maxPre() ? 1 : -1) * fPtr[pos+2];
#else
            int lit = -1 * fPtr[pos+2];
#endif
            assert(factor != 0);
            assert(lit != 0);
            _instance->objective.push_back({factor, lit});
            uniqueFactors.insert(factor);
            pos += 3;
        }
        _instance->nbUniqueWeights = uniqueFactors.size();
        // Sort the objective terms by weight in increasing order
        // (may help to find the required steps to take in solution-improving search)
        std::sort(_instance->objective.begin(), _instance->objective.end(),
            [&](const MaxSatInstance::ObjectiveTerm& termLeft, const MaxSatInstance::ObjectiveTerm& termRight) {
            return termLeft.factor < termRight.factor;
        });

        _instance->nbVars = _desc.getAppConfiguration().fixedSizeEntryToInt("__NV");
        _instance->sumOfWeights = 0;
        for (auto term : _instance->objective) _instance->sumOfWeights += term.factor;
        _instance->upperBound = std::min(_instance->upperBound, _instance->sumOfWeights);
        _instance->bestCost = ULONG_MAX;

        _instance->intervalSearch.reset(new IntervalSearch(_params.maxSatIntervalSkew()));
    }

    void pickEncodingStrategy() {
        _encoding_strat = encodingStrategyFor(*_instance);
        LOG(V2_INFO, "MAXSAT Using cardinality encoding %i\n", _encoding_strat);
    }

    // Encoding strategy for the given instance according to option -maxsat-card-encoding.
    MaxSatSearchProcedure::EncodingStrategy encodingStrategyFor(const MaxSatInstance& instance) {
        switch (_params.maxSatCardinalityEncoding()) {
        case 0: return MaxSatSearchProcedure::WARNERS_ADDER;
        case 1: return MaxSatSearchProcedure::DYNAMIC_POLYNOMIAL_WATCHDOG;
        case 2: return MaxSatSearchProcedure::GENERALIZED_TOTALIZER;
        case 3: return pickCardinalityEncoding(instance);
        case 4: return MaxSatSearchProcedure::VIRTUAL;
        default: return MaxSatSearchProcedure::NONE;
        }
    }

    void applyCoreGuidedResults(CoreGuidedSearch& coreGuided, SolutionWriter* writer, bool withLowerBound = true) {
        // core-guided lower bound => global lower bound
        size_t alt = coreGuided.getEncodedCost();
        if (withLowerBound && alt > _instance->lowerBound) {
            LOG(V2_INFO, "CG: LB=%lu (CG)\n", alt);
            _instance->lowerBound = alt;
        }
        // core-guided SAT solution => global upper bound & best cost
        alt = coreGuided.getBestGlobalCost();
        if (alt < _instance->upperBound) {
            LOG(V2_INFO, "CG: UB=%lu (CG)\n", alt);
            _instance->upperBound = alt;
        }
        if (alt < _instance->bestCost) {
            LOG(V2_INFO, "CG: BC=%lu (CG)\n", alt);
            _instance->bestCost = alt;
            _instance->bestSolution = coreGuided.getBestGlobalSolution();
            _instance->bestSolutionPreprocessLayer = _instance->preprocessLayer;
            if (writer) {
                writer->appendSolution(alt, _instance->bestSolution);
            }
        }
    }

#if MALLOB_USE_MAXPRE == 1
    void launchImprovingMaxPreRun(int updateLayer) {
        assert(!_maxpre_run_done);

        _instance_update.prepareForNext(_instance->lowerBound, _instance->upperBound);
        LOG(V3_VERB, "MAXSAT calling MaxPRE concurrently\n");
        _fut_instance_update = ProcessWideThreadPool::get().addTask([this, updateLayer]() {
            _maxpre_tid = Proc::getTid();
            auto& update = _instance_update;
            auto parser = StaticMaxSatParserStore::get(_desc.getId());

            // Decide on time limit based on the current preprocessing layer
            // and time remaining until external (job-specific and global) time limits are hit
            float time = Timer::elapsedSeconds();
            float timeLimit = _params.maxPreTimeoutPost() * std::pow(2, updateLayer);
            if (_desc.getWallclockLimit() > 0)
                timeLimit = std::min(timeLimit, std::max(0.01f, _desc.getWallclockLimit() - (time - _start_time)));
            if (_params.timeLimit() > 0)
                timeLimit = std::min(timeLimit, std::max(0.01f, _params.timeLimit() - time));

            // Perform actual preprocessing
            parser->preprocess(_params.maxPreTechniquesPost(), 0, timeLimit);

            // Report finished MaxPRE run
            const float timePreprocess = Timer::elapsedSeconds() - time;
            parser->getInstance(update.formula, update.objective, update.nbVars, update.nbReadClauses);
            LOG(V3_VERB, "MAXSAT MaxPRE layer=%i stat lits:%i vars:%i cls:%i obj:%lu lb:%lu ub:%lu timegranted:%.4f timetaken:%.4f\n",
                update.preprocessLayer, update.formula.size(), update.nbVars, update.nbReadClauses,
                update.objective.size(), parser->get_lb(), parser->get_ub(),
                timeLimit, timePreprocess);

            // Assess result
            if (update.formula.size() == 0 && update.nbVars == 0) {
                // Error in MaxPRE
                _update_result.error = true;
                _maxpre_run_done = true;
                return;
            }
            _update_result.boundsImproved = (parser->get_lb() > update.lowerBound || parser->get_ub() < update.upperBound);
            update.lowerBound = parser->get_lb();
            update.upperBound = parser->get_ub();
            _update_result.instanceImproved = update.nbVars <= 0.9 * _instance->nbVars
                || update.formula.size() <= 0.9 * _instance->formula.size()
                || update.objective.size() <= 0.9 * _instance->objective.size();
            _maxpre_run_done = true;
        });
    }

    void updateInstance(InstanceUpdate& update) {

        // remember important fields from any prior attempts
        auto lb = _instance->lowerBound;
        auto ub = _instance->upperBound;
        auto bestCost = _instance->bestCost;
        auto bestSolution = std::move(_instance->bestSolution);
        int preprocessorLayerOfBestSolution = _instance->bestSolutionPreprocessLayer;

        // construct new instance object
        _instance.reset(new MaxSatInstance(update.formula.data(), update.formula.size()));
        _instance->nbVars = update.nbVars;
        _desc.getAppConfiguration().updateFixedSizeEntry("__NV", update.nbVars);
        _desc.getAppConfiguration().updateFixedSizeEntry("__NC", update.nbReadClauses);
        _desc.getAppConfiguration().updateFixedSizeEntry("__NO", (int)update.objective.size());
        _instance->lowerBound = std::max(update.lowerBound, lb);
        _instance->upperBound = std::min(update.upperBound, ub);
        _instance->preprocessLayer = update.preprocessLayer;
        _instance->bestCost = bestCost;
        _instance->bestSolution = std::move(bestSolution);
        _instance->bestSolutionPreprocessLayer = preprocessorLayerOfBestSolution;
        tsl::robin_set<size_t> uniqueFactors;
        for (auto [weight, lit] : update.objective) {
            _instance->objective.push_back({weight, lit});
            uniqueFactors.insert(weight);
        }
        _instance->nbUniqueWeights = uniqueFactors.size();
        // Sort the objective terms by weight in increasing order
        // (may help to find the required steps to take in solution-improving search)
        std::sort(_instance->objective.begin(), _instance->objective.end(),
            [&](const MaxSatInstance::ObjectiveTerm& termLeft, const MaxSatInstance::ObjectiveTerm& termRight) {
            return termLeft.factor < termRight.factor;
        });
        _instance->sumOfWeights = 0;
        for (auto term : _instance->objective) _instance->sumOfWeights += term.factor;
        _instance->upperBound = std::min(_instance->upperBound, _instance->sumOfWeights);
        _instance->intervalSearch.reset(new IntervalSearch(_params.maxSatIntervalSkew()));
        pickEncodingStrategy();
    }
#endif

    // Heuristic picking a suitable cardinality encoding based on the objective function's properties.
    // Obtained by a mix of educated guesses and 1-minute runs on MaxSAT Eval'23 instances.
    MaxSatSearchProcedure::EncodingStrategy pickCardinalityEncoding(const MaxSatInstance& instance) {

        // For really tiny objective functions, GTE should always be the cheapest and most direct option.
        if (instance.objective.size() <= 5) return MaxSatSearchProcedure::GENERALIZED_TOTALIZER;

        // Large objective function or very large sum of weights
        // or very large base formula with decently large objective: Fallback to Adder.
        if (instance.objective.size() > 10'000 || instance.sumOfWeights > 1'000'000'000'000UL
                || (instance.formula.size() > 10'000'000 && instance.objective.size() > 5'000))
            return MaxSatSearchProcedure::WARNERS_ADDER;

        // Very small sum of weights, few unique weights, and a not too large problem
        // in terms of literals or objective terms: GTE can be used.
        if (instance.sumOfWeights <= 100 && instance.nbUniqueWeights <= 20
                && (instance.formula.size() <= 10'000'000 || instance.objective.size() <= 25))
            return MaxSatSearchProcedure::GENERALIZED_TOTALIZER;

        // Otherwise, default case of DPW.
        return MaxSatSearchProcedure::DYNAMIC_POLYNOMIAL_WATCHDOG;
    }

    MaxSatSearchProcedure* initializeSearchProcedure(char c, int index, MaxSatInstance& instance) {
        // Parse search strategy
        MaxSatSearchProcedure::SearchStrategy searchStrat;
        std::string label = std::to_string(index) + ":";
        switch (c) {
        case 'd':
            searchStrat = MaxSatSearchProcedure::DECREASING;
            label += "DEC";
            break;
        case 'i':
            searchStrat = MaxSatSearchProcedure::INCREASING;
            label += "INC";
            break;
        case 'b':
            searchStrat = MaxSatSearchProcedure::BISECTION;
            label += "BIS";
            break;
        case 'r':
            searchStrat = MaxSatSearchProcedure::NAIVE_REFINEMENT;
            label += "NRE";
            break;
        }
        // Initialize search procedure
        auto p = new MaxSatSearchProcedure(_params, _api, _desc, _dtask_tracker,
            instance, encodingStrategyFor(instance), searchStrat, label);
        return p;
    }

    int registerCrossSharingGroup(const std::string& label, int maxVar) {
        const int groupId = _api.getJsonInterface().getJobDescriptionIdAllocator().getId(label);
        _cross_sharing_var_bounds[groupId] = maxVar < 0 ? INT_MAX : maxVar;
        return groupId;
    }

    void handleIncomingSharedClauses(JobMessage& msg, CoreGuidedSearch* coreGuided) {
        const int srcGroup = msg.groupIdOfSender;
        if (!_cross_sharing_var_bounds.count(srcGroup)) {
            LOG(V4_VVER, "MAXSAT XXS dropping clauses of unknown group %i from #%i\n", srcGroup, msg.jobId);
            _cross_sharing_stats.nbDroppedBuffers++;
            return;
        }
        const int srcBound = _cross_sharing_var_bounds[srcGroup];
        
        int nbClauses = 0, nbLitsAdmissible = 0;
        msg.payload = filterBufferByVariableRange(msg.payload, 1, srcBound, nbClauses, nbLitsAdmissible);
        nbClauses = 0;
        BufferReader reader(msg.payload.data(), msg.payload.size(), 255, false);
        while (true) {
            const Mallob::Clause& clause = reader.getNextIncomingClause();
            if (!clause.begin) break;
            nbClauses++;
            const int maxLen = _params.maxSatCoreGuidedShareMaxLen();
            if (maxLen > 0 && clause.size - ClauseMetadata::numInts() > maxLen) {
                _cross_sharing_stats.nbTooLong++;
            }
        }
        _cross_sharing_stats.nbBuffers++;
        _cross_sharing_stats.nbClauses += nbClauses;
        const int nbTargets = forwardBuffer(msg.payload, nbClauses, srcGroup, srcBound, coreGuided);
        LOG(V4_VVER, "MAXSAT XXS %i cls of #%i, group %i (V<=%i) forwarded to %i targets\n",
            nbClauses, msg.jobId, srcGroup, srcBound, nbTargets);
    }

    int forwardBuffer(std::vector<int>& payload, int nbClauses, int srcGroup, int srcVarBound, CoreGuidedSearch* coreGuided) {
        const int maxLen = _params.maxSatCoreGuidedShareMaxLen();
        int nbTargets = 0;
        std::set<int> forwardedGroups;
        for (auto& search : searches) {
            const int group = search->getGroupId();
            if (group == srcGroup) continue; // shared via XTCS within the group
            if (forwardedGroups.count(group)) continue;
            if (!_cross_sharing_var_bounds.count(group)) continue;
            forwardedGroups.insert(group);
            const int bound = std::min(srcVarBound, _cross_sharing_var_bounds[group]);
            int nbForwarded, nbLits;
            auto buffer = filterBufferByVariableRange(payload, 1, bound, nbForwarded, nbLits, nullptr, maxLen);
            _cross_sharing_stats.nbBlocked += nbClauses - nbForwarded;
            if (nbForwarded == 0) continue;
            search->addCrossSharedClauses(buffer, nbForwarded);
            _cross_sharing_stats.nbForwardedToSearchers += nbForwarded;
            nbTargets++;
        }
        if (coreGuided && srcGroup != _cross_sharing_cg_group) {
            // Only forward variables the core-guided solver already knows
            const int cgBound = _share_vars >= 1 ? coreGuided->getNbSubmittedVars() : (int) _instance->nbVars;
            const int bound = std::min(srcVarBound, cgBound);
            int nbForwarded, nbLits;
            auto buffer = filterBufferByVariableRange(payload, 1, bound, nbForwarded, nbLits, nullptr, maxLen);
            _cross_sharing_stats.nbBlocked += nbClauses - nbForwarded;
            if (nbForwarded > 0) {
                coreGuided->addCrossSharedClauses(buffer);
                _cross_sharing_stats.nbForwardedToCoreGuided += nbForwarded;
                nbTargets++;
            }
        }
        return nbTargets;
    }

    void logCrossSharingStats() const {
        if (!_cross_sharing) return;
        const auto& st = _cross_sharing_stats;
        LOG(V2_INFO, "MAXSAT XXS summary: received %lu cls in %lu bufs (%lu dropped bufs), forwarded %lu cls to searchers"
            " and %lu cls to CG, blocked %lu by variable bounds or length (%lu received cls too long)\n", st.nbClauses,
            st.nbBuffers, st.nbDroppedBuffers, st.nbForwardedToSearchers, st.nbForwardedToCoreGuided, st.nbBlocked,
            st.nbTooLong);
        LOG(V2_INFO, "MAXSAT XXS flushed %lu deferred cls\n", st.nbDeferredFlushedClauses);
    }

    bool isTimeoutHit() const {
        if (_params.timeLimit() > 0 && Timer::elapsedSeconds() >= _params.timeLimit())
            return true;
        if (_desc.getWallclockLimit() > 0 && (Timer::elapsedSeconds() - _start_time) >= _desc.getWallclockLimit())
            return true;
        if (Terminator::isTerminating())
            return true;
        return false;
    }

    void tryStopAllSearches(std::list<std::unique_ptr<MaxSatSearchProcedure>>& searches) {
        while (true) {
            bool allIdle = true;
            for (auto& search : searches) {
                if (!search->isIdle() && !search->isEncoding()) {
                    if (!search->isNonblockingSolvePending()) search->processNonblockingSolveResult();
                    else search->interrupt();
                }
                if (search->isDoneEncoding()) {}
                if (!search->isIdle()) allIdle = false;
            }
            if (allIdle) return;
            usleep(1000 * 1); // 1 ms
        }
    }

    void tryDeleteOldSearches(std::list<std::unique_ptr<MaxSatSearchProcedure>>& searchesToFinalize) {
        for (auto it = searchesToFinalize.begin(); it != searchesToFinalize.end(); ) {
            auto& search = *it;
            if (search->canBeFinalized()) {
                search->finalize();
                it = searchesToFinalize.erase(it);
            } else {
                ++it;
            }
        }
    }

    std::vector<int> reconstructSolutionToOriginalProblem(bool recountCost) {
        size_t cost = _instance->bestCost;
        std::vector<int> sol = _instance->bestSolution;
#if MALLOB_USE_MAXPRE == 1
        if (_params.maxPre()) {  
            auto parser = StaticMaxSatParserStore::get(_desc.getId());
            sol = parser->reconstruct(_instance->bestSolution,
                recountCost ? &cost : nullptr,
                _instance->bestSolutionPreprocessLayer, true, 1);
            if (recountCost) {
                LOG(V2_INFO, "MAXSAT MAXPRE cost recount: %lu -> %lu\n", _instance->bestCost, cost);
                _instance->bestCost = cost;
                _instance->upperBound = std::min(_instance->upperBound, cost);
            }
        }
#endif
        sol[0] = sol.size();
        sol.resize(sol.size() + 2);
        * (unsigned long*) (sol.data()+sol.size()-2) = cost;
        return sol;
    }
};
