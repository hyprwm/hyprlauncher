#include "Fuzzy.hpp"
#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>

#include <unistd.h>

#include <hyprutils/string/String.hpp>

using namespace Hyprutils::String;

// common prefix length for the winkler bonus, capped at 4
static size_t winklerPrefix(std::string_view query, std::string_view test) {
    size_t prefixLen = 0;
    size_t maxPrefix = std::min({query.length(), test.length(), sc<size_t>(4)});
    for (size_t i = 0; i < maxPrefix; ++i) {
        if (query[i] == test[i])
            ++prefixLen;
        else
            break;
    }

    return prefixLen;
}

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
    return jaro + (winklerPrefix(query, test) * 0.1F * (1.0F - jaro));
}

// a cheap set of the bytes in str. Collisions only make it less precise.
static uint64_t charMask(std::string_view str) {
    uint64_t mask = 0;
    for (const char c : str) {
        mask |= 1ULL << (c & 63);
    }

    return mask;
}

// cheap upper bound of jaroWinkler(query, test), used to skip it when it can't matter
static float jaroWinklerUpperBound(std::string_view query, std::string_view test, uint64_t testMask) {
    // every match needs its char to be somewhere in test, and test chars can only match once
    size_t matches = 0;
    for (const char c : query) {
        if (testMask & (1ULL << (c & 63)))
            ++matches;
    }

    matches = std::min(matches, test.length());

    if (!matches)
        return 0.F;

    // same as jaroWinkler, assuming no transpositions
    const float jaro = (sc<float>(matches) / query.length() + sc<float>(matches) / test.length() + 1.F) / 3.F;

    return jaro + (winklerPrefix(query, test) * 0.1F * (1.0F - jaro));
}

//
constexpr float MIN_FUZZY_TO_COUNT    = 0.75F;
constexpr float MIN_SALIENT_MATCH     = 0.3F;
constexpr float MIN_TOKEN_MATCH       = 0.15F;
constexpr float POPULARITY_FACTOR     = 0.08F;
constexpr float NO_SALIENT_PENALTY    = 0.01F;
constexpr float EXACT_MATCH_SCORE     = 2.0F;
constexpr float SUBSTRING_MATCH_SCORE = 0.7F;

// a jaroWinkler score below this can't change a token's match: it loses to any substring
// match, and pure fuzzy matches below MIN_FUZZY_TO_COUNT count as no match
constexpr float MIN_JW_TO_MATTER = std::min(SUBSTRING_MATCH_SCORE, MIN_FUZZY_TO_COUNT);

// covers float rounding in jaroWinklerUpperBound
constexpr float JW_BOUND_EPSILON = 0.001F;

//
static float tokenBestMatch(std::string_view qt, uint64_t qtMask, bool isLast, const SFuzzable& cand) {
    if (qt.empty())
        return 0.F;

    float best             = 0.F;
    bool  hasExplicitMatch = false; // prefix or substring match

    for (const auto& token : cand.tokens) {
        const auto ct = cand.view(token);

        // ct can only be, start with or contain qt if it has all of its chars
        if ((qtMask & ~token.charMask) == 0) {
            if (ct == qt)
                return 1.F;

            // strong prefix match - especially important for the last token (partial typing)
            if (ct.starts_with(qt)) {
                hasExplicitMatch = true;
                if (isLast) {
                    // last token prefix match - user is still typing
                    best = std::max(best, 0.95F);
                } else
                    best = std::max(best, 0.98F);
            } else if (ct.contains(qt)) {
                hasExplicitMatch = true;
                best             = std::max(best, SUBSTRING_MATCH_SCORE);
            }
        }

        // jaroWinkler is expensive, skip it if it can't beat what we have
        if (jaroWinklerUpperBound(qt, ct, token.charMask) + JW_BOUND_EPSILON >= std::max(best, MIN_JW_TO_MATTER))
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

// std::isspace is a libc call, which is too slow for the hot path
static bool isWhitespace(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '\f' || c == '\r';
}

// splits on whitespace, skipping empty tokens
static void splitTokens(std::string_view in, std::vector<std::string_view>& out) {
    out.clear();

    size_t begin = 0;
    for (size_t i = 0; i <= in.size(); ++i) {
        if (i < in.size() && !isWhitespace(in[i]))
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

        tokenMasks.reserve(tokens.size());
        for (const auto& t : tokens) {
            tokenMasks.emplace_back(charMask(t));
        }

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
    std::vector<uint64_t>         tokenMasks;
    size_t                        rawSize    = 0;
    size_t                        salientIdx = 0;
};

static float scoreCandidate(const SQuery& query, const SFuzzable& cand, float popFactor) {
    // exact matches occupy a reserved band above any achievable fuzzy score, so a popular
    // partial match can never outrank them; popularity only orders matches within a band
    if (query.trimmed == cand.view(cand.trimmed))
        return EXACT_MATCH_SCORE + popFactor;

    if (query.tokens.empty() || cand.tokens.empty())
        return 0.F;

    float sum          = 0.F;
    float salientMatch = 0.F;
    for (size_t i = 0; i < query.tokens.size(); ++i) {
        const float match = tokenBestMatch(query.tokens[i], query.tokenMasks[i], i == query.tokens.size() - 1, cand);

        // if ANY token matches poorly, penalize heavily
        if (match < MIN_TOKEN_MATCH)
            return 0.F;

        if (i == query.salientIdx)
            salientMatch = match;

        sum += match;
    }

    float base = sum / sc<float>(query.tokens.size()); // normalize it

    // if salient token doesn't match strongly, kill the score
    if (salientMatch < MIN_SALIENT_MATCH)
        base *= NO_SALIENT_PENALTY;

    float lenDiff   = float(std::abs(int(query.rawSize) - int(cand.str.size())));
    float lenFactor = std::exp(-lenDiff / 25.f);

    return base * lenFactor * popFactor;
}

// scores[i] is the score of in[i]
static void workerFn(std::vector<float>& scores, const std::vector<SP<IFinderResult>>& in, const SQuery& query, size_t start, size_t end) {
    for (size_t i = start; i < end; ++i) {
        const float popFactor = 1.F + (POPULARITY_FACTOR * std::log1p(std::max(0.F, sc<float>(in[i]->frequency()))));

        float       bestScore = 0.F;
        for (auto const& candidate : in[i]->fuzzables()) {
            auto score = scoreCandidate(query, candidate, popFactor);
            bestScore  = std::max(score, bestScore);
        }
        scores[i] = bestScore;
    }
}

static std::vector<SP<IFinderResult>> getBestResultsStable(const std::vector<float>& scores, const std::vector<SP<IFinderResult>>& in, size_t n) {
    const size_t        count = std::min(scores.size(), n);

    std::vector<size_t> order;

    // most entries don't match, only sort the ones that do
    for (size_t i = 0; i < scores.size(); ++i) {
        if (scores[i] > 0.F)
            order.emplace_back(i);
    }

    // highest score first, ties keep their original order
    const size_t sorted = std::min(order.size(), count);
    std::ranges::partial_sort(order, order.begin() + sorted, [&scores](size_t a, size_t b) { return scores[a] != scores[b] ? scores[a] > scores[b] : a < b; });
    order.resize(sorted);

    // pad with non-matching entries in their original order
    for (size_t i = 0; i < scores.size() && order.size() < count; ++i) {
        if (scores[i] <= 0.F)
            order.emplace_back(i);
    }

    std::vector<SP<IFinderResult>> resVec;
    resVec.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        resVec.emplace_back(in[order[i]]);
    }

    return resVec;
}

// persistent worker threads, spawning new ones for every query is expensive. Never destroyed, the threads just park.
class CWorkerPool {
  public:
    explicit CWorkerPool(size_t threads) {
        for (size_t i = 0; i < threads; ++i) {
            m_threads.emplace_back([this, i] { workerLoop(i); });
        }
    }

    // runs job(0) ... job(jobs - 1) on the workers and waits for all of them. jobs can't exceed the thread count.
    void run(size_t jobs, const std::function<void(size_t)>& job) {
        std::lock_guard  runLock(m_runMutex);
        std::unique_lock lock(m_mutex);

        m_job     = &job;
        m_jobs    = jobs;
        m_pending = jobs;
        ++m_generation;

        m_wakeCV.notify_all();
        m_doneCV.wait(lock, [this] { return m_pending == 0; });

        m_job = nullptr;
    }

  private:
    void workerLoop(size_t idx) {
        uint64_t         seenGeneration = 0;
        std::unique_lock lock(m_mutex);

        while (true) {
            m_wakeCV.wait(lock, [&] { return m_generation != seenGeneration; });

            seenGeneration = m_generation;

            if (idx >= m_jobs)
                continue;

            const auto* job = m_job;

            lock.unlock();
            (*job)(idx);
            lock.lock();

            if (--m_pending == 0)
                m_doneCV.notify_one();
        }
    }

    std::vector<std::thread>           m_threads;
    std::mutex                         m_runMutex, m_mutex;
    std::condition_variable            m_wakeCV, m_doneCV;
    const std::function<void(size_t)>* m_job        = nullptr;
    size_t                             m_jobs       = 0;
    size_t                             m_pending    = 0;
    uint64_t                           m_generation = 0;
};

static constexpr const decltype(sysconf(0)) MAX_THREADS = 10;

// handing work to a thread costs about as much as scoring this many entries, so don't bother with less
static constexpr const decltype(sysconf(0)) MIN_ENTRIES_PER_THREAD = 125;

// cpu count, capped at MAX_THREADS
static decltype(sysconf(0)) maxThreads() {
    auto threads = sysconf(_SC_NPROCESSORS_ONLN);
    if (threads < 1)
        threads = 8;

    return std::min(threads, MAX_THREADS);
}

//
std::vector<SP<IFinderResult>> Fuzzy::getNResults(const std::vector<SP<IFinderResult>>& in, const std::string& query, size_t results) {
    const SQuery       preparedQuery{query};

    std::vector<float> scores;
    scores.resize(in.size());

    static const auto MAX     = maxThreads();
    const auto        THREADS = std::min(MAX, sc<decltype(MAX)>(in.size()) / MIN_ENTRIES_PER_THREAD);

    if (THREADS > 1) {
        // leaked on purpose, so exiting mid-query can't destroy it under the query thread
        static auto* const pool = new CWorkerPool(MAX);

        const size_t       perThread = in.size() / THREADS;
        pool->run(THREADS, [&](size_t i) {
            const size_t begin = i * perThread;
            const size_t end   = i == sc<size_t>(THREADS - 1) ? in.size() : begin + perThread;
            workerFn(scores, in, preparedQuery, begin, end);
        });
    } else
        workerFn(scores, in, preparedQuery, 0, in.size());

    return getBestResultsStable(scores, in, results);
}

// sub has to be a view into str
static SFuzzable::SRange makeRange(std::string_view str, std::string_view sub) {
    return {.begin = sc<uint32_t>(sub.data() - str.data()), .length = sc<uint32_t>(sub.size()), .charMask = charMask(sub)};
}

// NOLINTNEXTLINE SHUT THE FUCK UP
std::vector<SFuzzable> Fuzzy::createFuzzableStrings(std::vector<std::string_view>&& strings, bool toLowercase) {
    std::vector<SFuzzable> fuzzables{};
    fuzzables.reserve(strings.size());

    std::vector<std::string_view> tokens;

    for (auto&& sv : strings) {
        SFuzzable fuzzable;
        fuzzable.str.resize(sv.size());

        if (toLowercase)
            std::ranges::transform(sv, fuzzable.str.begin(), ::tolower);
        else
            fuzzable.str.assign(sv);

        // split once here, so queries don't have to
        const std::string_view str = fuzzable.str;
        fuzzable.trimmed           = makeRange(str, trim(str));

        splitTokens(str, tokens);
        fuzzable.tokens.reserve(tokens.size());
        for (const auto& t : tokens) {
            fuzzable.tokens.emplace_back(makeRange(str, t));
        }

        fuzzables.emplace_back(std::move(fuzzable));
    }

    return fuzzables;
}
