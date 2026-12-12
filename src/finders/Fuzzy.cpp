#include "Fuzzy.hpp"
#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <thread>
#include <unordered_set>

#include <unistd.h>

#include <hyprutils/string/VarList2.hpp>
#include <hyprutils/string/String.hpp>

using namespace Hyprutils::String;

static float jaroWinkler(const std::string_view& query, const std::string_view& test) {
    const auto LENGTH_A = query.length();
    const auto LENGTH_B = test.length();

    if (!LENGTH_A && !LENGTH_B)
        return 0;

    const auto MATCH_DISTANCE = LENGTH_A == 1 && LENGTH_B == 1 ? 0 : ((std::max(LENGTH_A, LENGTH_B) / 2) - 1);

    // avoid heap allocations for the common case, this is called very often
    constexpr size_t                  SMALL_LENGTH = 128;
    std::array<uint8_t, SMALL_LENGTH> smallA, smallB;
    std::vector<uint8_t>              bigA, bigB;
    uint8_t*                          matchesA = smallA.data();
    uint8_t*                          matchesB = smallB.data();

    if (LENGTH_A > SMALL_LENGTH) {
        bigA.resize(LENGTH_A);
        matchesA = bigA.data();
    }

    if (LENGTH_B > SMALL_LENGTH) {
        bigB.resize(LENGTH_B);
        matchesB = bigB.data();
    }

    std::fill_n(matchesA, LENGTH_A, 0);
    std::fill_n(matchesB, LENGTH_B, 0);

    size_t matches = 0;
    for (size_t i = 0; i < LENGTH_A; ++i) {
        const size_t start = (i > MATCH_DISTANCE ? i - MATCH_DISTANCE : 0);
        const size_t end   = std::min(i + MATCH_DISTANCE + 1, LENGTH_B);
        for (size_t j = start; j < end; ++j) {
            if (matchesB[j] || query[i] != test[j])
                continue;
            matchesA[i] = true;
            matchesB[j] = true;
            ++matches;
            break;
        }
    }

    if (!matches)
        return 0.F;

    float  t = 0.F;
    size_t k = 0;
    for (size_t i = 0; i < LENGTH_A; ++i) {
        if (!matchesA[i])
            continue;

        while (k < LENGTH_B && !matchesB[k]) {
            ++k;
        }

        if (query[i] != test[k])
            t += 0.5F;

        ++k;
    }

    float jaro = (sc<float>(matches) / LENGTH_A + sc<float>(matches) / LENGTH_B + (matches - t) / sc<float>(matches)) / 3.F;

    // winkler prefix bonus
    size_t prefixLen = 0;
    size_t maxPrefix = std::min({LENGTH_A, LENGTH_B, sc<size_t>(4)});
    for (size_t i = 0; i < maxPrefix; ++i) {
        if (query[i] == test[i])
            ++prefixLen;
        else
            break;
    }

    return jaro + (prefixLen * 0.1F * (1.0F - jaro));
}

//
constexpr float MIN_FUZZY_TO_COUNT = 0.75F;
constexpr float MIN_SALIENT_MATCH  = 0.3F;
constexpr float MIN_TOKEN_MATCH    = 0.15F;
constexpr float POPULARITY_FACTOR  = 0.08F;
constexpr float NO_SALIENT_PENALTY = 0.01F;
constexpr float EXACT_MATCH_SCORE  = 2.0F;

//
static float tokenBestMatch(std::string_view qt, std::string_view lastQ, const std::unordered_set<std::string_view>& cset, const std::vector<std::string_view>& cTok) {
    if (qt.empty())
        return 0.F;
    if (cset.contains(qt))
        return 1.F;

    float best             = 0.F;
    bool  hasExplicitMatch = false; // prefix or substring match

    for (auto ct : cTok) {
        // strong prefix match - especially important for the last token (partial typing)
        if (ct.starts_with(qt)) {
            hasExplicitMatch = true;
            if (!lastQ.empty() && qt == lastQ) {
                // last token prefix match - user is still typing
                best = std::max(best, 0.95F);
            } else
                best = std::max(best, 0.98F);
        } else if (ct.contains(qt)) {
            hasExplicitMatch = true;
            best             = std::max(best, 0.7F);
        }

        best = std::max(best, jaroWinkler(qt, ct));
    }

    // if we have an explicit match (prefix/substring), return the score directly
    if (hasExplicitMatch)
        return best;

    // for pure fuzzy matches, require minimum quality
    if (best < MIN_FUZZY_TO_COUNT)
        return 0.F;
    return (best - MIN_FUZZY_TO_COUNT) / (1.F - MIN_FUZZY_TO_COUNT);
}

// splits on whitespace, skipping empty tokens
static void splitTokens(std::string_view in, std::vector<std::string_view>& out) {
    out.clear();

    size_t begin = 0;
    for (size_t i = 0; i <= in.size(); ++i) {
        if (i < in.size() && !std::isspace(sc<unsigned char>(in[i])))
            continue;

        if (i > begin)
            out.emplace_back(in.substr(begin, i - begin));

        begin = i + 1;
    }
}

// query data shared by all candidates. Views point into lower, so this can't be copied or moved.
struct SQuery {
    explicit SQuery(const std::string& query) : lower(query), rawSize(query.size()) {
        std::ranges::transform(lower, lower.begin(), ::tolower);
        trimmed = trim(std::string_view{lower});
        splitTokens(lower, tokens);

        // pick salient token as longest
        for (size_t i = 0; i < tokens.size(); ++i) {
            if (tokens[i].size() > tokens[salientIdx].size())
                salientIdx = i;
        }
    }

    SQuery(const SQuery&)                                  = delete;
    SQuery&                       operator=(const SQuery&) = delete;

    std::string                   lower;
    std::string_view              trimmed;
    std::vector<std::string_view> tokens;
    size_t                        rawSize    = 0;
    size_t                        salientIdx = 0;
};

static float scoreCandidate(const SQuery& query, std::string_view cand, float freq) {
    const float popFactor = 1.F + (POPULARITY_FACTOR * std::log1p(std::max(0.F, freq)));

    // exact matches occupy a reserved band above any achievable fuzzy score, so a popular
    // partial match can never outrank them; popularity only orders matches within a band
    if (query.trimmed == trim(std::string{cand}))
        return EXACT_MATCH_SCORE + popFactor;

    CVarList2                     cTokens(std::string{cand}, 0, 's', true, false);

    std::vector<std::string_view> cTok;
    cTok.reserve(cTokens.size());
    for (const auto& c : cTokens) {
        cTok.emplace_back(c);
    }

    if (query.tokens.empty() || cTok.empty())
        return 0.F;

    std::unordered_set<std::string_view> cset;
    cset.reserve(cTok.size());
    for (auto t : cTok) {
        cset.insert(t);
    }

    std::string_view lastQ   = query.tokens.back();
    std::string_view salient = query.tokens[query.salientIdx];

    float            sum      = 0.F;
    float            minMatch = 1.F;
    for (auto qt : query.tokens) {
        float match = tokenBestMatch(qt, lastQ, cset, cTok);
        sum += match;
        minMatch = std::min(minMatch, match);
    }

    // if ANY token matches poorly, penalize heavily
    if (minMatch < MIN_TOKEN_MATCH)
        return 0.F;

    float base = sum / sc<float>(query.tokens.size()); // normalize it

    // if salient token doesn't match strongly, kill the score
    float salientMatch = tokenBestMatch(salient, lastQ, cset, cTok);
    if (salientMatch < MIN_SALIENT_MATCH)
        base *= NO_SALIENT_PENALTY;

    float lenDiff   = float(std::abs(int(query.rawSize) - int(cand.size())));
    float lenFactor = std::exp(-lenDiff / 25.f);

    return base * lenFactor * popFactor;
}

struct SScoreData {
    float             score = 0.F;
    SP<IFinderResult> result;
    size_t            idx = 0;
};

static void workerFn(std::vector<SScoreData>& scores, const std::vector<SP<IFinderResult>>& in, const SQuery& query, size_t start, size_t end) {
    for (size_t i = start; i < end; ++i) {
        auto& ref = scores[i];

        float bestScore = 0.F;
        for (auto const& candidate : in[i]->fuzzables()) {
            auto score = scoreCandidate(query, candidate, in[i]->frequency());
            bestScore  = std::max(score, bestScore);
        }
        ref.score = bestScore;

        ref.result = in[i];
        ref.idx    = i;
    }
}

static std::vector<SP<IFinderResult>> getBestResultsStable(std::vector<SScoreData>& data, size_t n) {
    std::vector<SP<IFinderResult>> resVec;
    resVec.resize(std::min(data.size(), n));

    static auto getBestResult = [](std::vector<SScoreData>& data) -> typename std::vector<SScoreData>::iterator {
        typename std::vector<SScoreData>::iterator result    = data.begin();
        float                                      bestScore = -1.F;
        for (auto it = data.begin(); it != data.end(); ++it) {
            if (it->score > bestScore && it->score >= 0.F) {
                bestScore = it->score;
                result    = it;
            }
        }

        return result;
    };

    for (size_t i = 0; i < std::min(data.size(), n); ++i) {
        auto it   = getBestResult(data);
        it->score = -1.F; // reset, don't get it again
        resVec[i] = it->result;
    }

    return resVec;
}

static constexpr const decltype(sysconf(0)) MAX_THREADS = 10;

//
std::vector<SP<IFinderResult>> Fuzzy::getNResults(const std::vector<SP<IFinderResult>>& in, const std::string& query, size_t results) {
    const SQuery            preparedQuery{query};

    std::vector<SScoreData> scores;
    scores.resize(in.size());

    if (in.size() > 100) {
        // If we have more than 100 elements, we can run this in threads.
        // For smaller sets this doesn't make much sense
        // Value 100 was picked because I felt like it's a good one™.
        auto THREADS = sysconf(_SC_NPROCESSORS_ONLN);
        if (THREADS < 1)
            THREADS = 8;
        THREADS = std::min(THREADS, MAX_THREADS);

        std::vector<std::thread> workerThreads;
        workerThreads.resize(THREADS);
        size_t workElDone = 0, workElPerThread = in.size() / THREADS;
        for (long i = 0; i < THREADS; ++i) {
            if (i == THREADS - 1) {
                workerThreads[i] = std::thread([&, begin = workElDone] { workerFn(scores, in, preparedQuery, begin, in.size()); });
                break;
            }
            workerThreads[i] = std::thread([&, begin = workElDone, end = workElDone + workElPerThread] { workerFn(scores, in, preparedQuery, begin, end); });

            workElDone += workElPerThread;
        }

        for (auto& t : workerThreads) {
            if (t.joinable())
                t.join();
        }

        workerThreads.clear();
    } else
        workerFn(scores, in, preparedQuery, 0, in.size());

    return getBestResultsStable(scores, results);
}

// NOLINTNEXTLINE SHUT THE FUCK UP
std::vector<std::string> Fuzzy::createFuzzableStrings(std::vector<std::string_view>&& strings, bool toLowercase) {
    std::vector<std::string> fuzzables{};
    fuzzables.reserve(strings.size());

    for (auto&& sv : strings) {
        std::string fuzzable;
        fuzzable.resize(sv.size());

        if (toLowercase)
            std::ranges::transform(sv, fuzzable.begin(), ::tolower);
        else
            fuzzable.assign(sv);

        fuzzables.emplace_back(std::move(fuzzable));
    }

    return fuzzables;
}
