/**
 * @file contract.h
 * @brief The compile-time SLA contract solver: exact feasibility, corner-optimal synthesis.
 *
 * A contract is a pair of budgets promised for a compilation unit -- a memory budget `M_max`
 * and a collector pause budget `P_max` -- together with the live set `L` they are promised
 * against. The solver answers one question exactly, in integers, with the arithmetic of the
 * machine-checked roofline model: **is there a reclamation policy that keeps both budgets, and
 * which one sets the corner?** When the answer is yes it names the corner `(b*, r*, lambda)`
 * and the runtime knobs that realize it; when it is no it names the number that has to move.
 *
 * The two budgets and the live set arrive on the command line and sit in `Ctx` (see
 * `ContractSpec` in base.h); the calibrated constants they are judged with sit next to them in
 * `ContractCalib`, and `tests/reclaim-contract/roofline.py` holds both to the values the
 * runtime and the proof use. This header owns the arithmetic; the driver owns the flags and
 * the code
 * generator owns the place in the emitted C where the synthesized knobs must land.
 */
#ifndef EXTC_CONTRACT_H
#define EXTC_CONTRACT_H

#include "base.h"

#include <stdio.h>

/** @brief Longest reason string the solver records for an infeasible contract. */
#define EXTC_CONTRACT_WHY 512

/**
 * @brief How a contract stands for one compilation unit.
 *
 * `CONTRACT_OFF` is the only state a build without contract flags can be in, and it is the
 * state in which the generator emits nothing at all.
 */
typedef enum {
    CONTRACT_OFF = 0,   /*!< no contract was asked for: the product is unchanged */
    CONTRACT_ELIDED,    /*!< the unit is T0 (no reclamation runtime): met with 0 overhead */
    CONTRACT_FEASIBLE,  /*!< a policy meets both budgets; the result names it */
    CONTRACT_INFEASIBLE /*!< no policy meets them; the compilation must fail */
} ContractStatus;

/**
 * @brief Everything the solver decided about one unit, in the units the emitted C uses.
 *
 * `bStar` / `mMin` / `rMin` / `rMax` / `pMin` are exact integers or exact rationals; only
 * `lambdaE4` is a rounded presentation of an exact rational (4 decimal places, in ns/B).
 */
typedef struct {
    ContractStatus     status;       /*!< outcome */
    int                tier;         /*!< EXTC_RC_TIER of the unit: 0 means no runtime */
    long long          live;         /*!< L in bytes */
    unsigned long long memMax;       /*!< M_max in bytes, 0 when no memory budget was given */
    unsigned long long pausePs;      /*!< P_max in picoseconds, 0 when none was given */
    long long          pOnePs;       /*!< P(1), the pause floor, in picoseconds */
    long long          bStar;        /*!< the corner's batch (0 when there is none) */
    long long          mMin;         /*!< exact minimum feasible memory at bStar, bytes */
    long long          rMinNum;      /*!< r_min(bStar) numerator */
    long long          rMinDen;      /*!< r_min(bStar) denominator */
    long long          rMaxNum;      /*!< r_max(M_max) numerator, 0 when there is no M_max */
    long long          rMaxDen;      /*!< r_max(M_max) denominator, 0 when there is no M_max */
    long long          pMinPs;       /*!< P_min(M_max) in ps, 0 when unreachable within bCap */
    int                fail;         /*!< which floor rejected the contract (0 = none) */
    long long          lambdaE4;     /*!< lambda_opt in ns/B times 10000, rounded */
    long long          defBatchMax;  /*!< EXTC_RC_MARK_BATCH_MAX to define */
    long long          defStepPopMax;/*!< EXTC_RC_MARK_STEP_POP_MAX to define */
    long long          defBatchPop;  /*!< EXTC_RC_MARK_BATCH_POP to define */
    long long          defColdBatch; /*!< EXTC_RC_MARK_COLD_BATCH to define */
    long long          defDeadlineUs;/*!< EXTC_RC_SEG_DEADLINE_US to define */
    long long          defScanChunk; /*!< EXTC_RC_SCAN_CHUNK to define */
    long long          defStepWords; /*!< EXTC_RC_SCAN_STEP_WORDS to define */
    long long          defCheckWords;/*!< EXTC_RC_SEG_CHECK_WORDS to define */
    bool               defSegKnobs;  /*!< the four segment knobs are part of the contract */
    char               why[EXTC_CONTRACT_WHY]; /*!< why it is infeasible, or which floor */
} ContractResult;

/** @brief The calibrated roofline constants as exact integers. */
extern const ContractCalib contractCalibDefault;

/**
 * @brief Parse a memory size (`7MB`, `256KiB`, `4483156`) into bytes.
 *
 * Units: `B`/`bytes`, `K`/`KB` (1000), `KiB` (1024), `M`/`MB`, `MiB`, `G`/`GB`, `GiB`,
 * `T`/`TB`, `TiB`; case is ignored and so is one space between the number and the unit. A
 * bare number is bytes. Zero and values above 64 GiB are rejected: a budget of zero promises
 * nothing, and a live set that large leaves no room for the solver's 128-bit products.
 *
 * @param text    The argument as it was written on the command line.
 * @param out     Receives the size in bytes.
 * @param why     Receives a one-line explanation when the parse fails.
 * @param whyCap  Capacity of `why`.
 * @return        `true` when `text` was a size.
 */
bool contractParseSize(const char *text, unsigned long long *out, char *why, size_t whyCap);

/**
 * @brief Parse a duration (`500ns`, `2us`, `40ms`, `1s`) into picoseconds.
 *
 * Units: `ps`, `ns` (the default for a bare number), `us`, `ms`, `s`; case is ignored and so
 * is one space between the number and the unit. Zero is rejected.
 *
 * @param text    The argument as it was written on the command line.
 * @param out     Receives the duration in picoseconds.
 * @param why     Receives a one-line explanation when the parse fails.
 * @param whyCap  Capacity of `why`.
 * @return        `true` when `text` was a duration.
 */
bool contractParsePause(const char *text, unsigned long long *out, char *why, size_t whyCap);

/**
 * @brief Load a calibration profile (`key=value` per line) over the built-in constants.
 *
 * Keys are the model's own names: `kappa_M` and `g` as decimals (`1.010`, `2.76`), `K`, `B`,
 * `tau_t`, `tau_s`, `W_s`, `W_64`, `c_0`, `bCap`, `c_t`, `c_sF`; the pairs `kn`/`kd` and
 * `gn`/`gd` are accepted in place of the two decimals. Blank lines and `#` comments are
 * skipped. A profile that leaves a constant out keeps the calibrated value for it. Every
 * value has to stay below 2^20, and a key that is an integer rejects a fractional spelling:
 * the bound is what keeps the solver's 128-bit products inside 2^127.
 *
 * @param cal     Constants to overwrite in place (start from `contractCalibDefault`).
 * @param path    Profile path.
 * @param why     Receives a one-line explanation when the file is rejected.
 * @param whyCap  Capacity of `why`.
 * @return        `true` when the whole profile was read and every value was in range.
 */
bool contractCalibLoad(ContractCalib *cal, const char *path, char *why, size_t whyCap);

/**
 * @brief Set a spec to "no contract", which is what a build without the flags carries.
 * @param spec  Spec to initialize.
 */
void contractSpecInit(ContractSpec *spec);

/**
 * @brief Judge a contract against one unit and name the corner-optimal policy.
 *
 * The judgement is the roofline model's, exactly: the pause law
 * `P(b) = b*tau_t + W_s*W64*tau_s + c_0`, the keep-up lower bound `r_min(b) = 1 + g*K/b`,
 * the memory upper bound `r_max(M) = 1 + (M - L - B)/(kappa_M*L)`, and feasibility as the
 * cross-multiplied inequality `M >= L + B + L*kappa_M*g*K/b`. `tier` 0 (a unit with no
 * reclamation runtime) short-circuits to `CONTRACT_ELIDED`; the event tier (1) has no sweep
 * step to bound, so its pause budget costs nothing and its batch is `bCap`.
 *
 * @param spec  Budgets from the command line.
 * @param cal   Constants to judge with.
 * @param tier  `EXTC_RC_TIER` the unit settled on (0 = no reclamation runtime).
 * @param out   Receives the verdict and the synthesized knobs.
 */
void contractSolve(const ContractSpec *spec, const ContractCalib *cal, int tier,
                   ContractResult *out);

/** @brief Failures `ContractResult.fail` can name, in the order the solver tests them. */
#define CONTRACT_FAIL_NONE    0   /*!< no floor rejected the contract */
#define CONTRACT_FAIL_PAUSE   1   /*!< P_max is below P(1), so no batch fits */
#define CONTRACT_FAIL_RESERVE 2   /*!< M_max is not above L + B */
#define CONTRACT_FAIL_HEAP    3   /*!< M_max is above L + B but below M_min(b*) */

/**
 * @brief Write the machine-readable `[contract]` header comment into the generated C.
 *
 * One line, `key=value` pairs, so a person and an automated gate read the same text.
 *
 * @param out   Buffer the generated C is being written to.
 * @param spec  Budgets from the command line.
 * @param res   The solver's verdict.
 */
void contractEmitHeader(Buf *out, const ContractSpec *spec, const ContractResult *res);

/**
 * @brief Write the synthesized `#define` overrides, ahead of the reclamation runtime.
 *
 * The runtime's own knobs are guarded by `#ifndef`, so a definition written here wins. The
 * values are the corner-optimal policy's (`thm:optimal`); the block also carries the derived
 * memory wall and, when the pause budget is below the runtime's segment deadline, the four
 * scan-segment knobs.
 *
 * @param out   Buffer the generated C is being written to.
 * @param spec  Budgets from the command line.
 * @param res   The solver's verdict; only a reclaiming tier emits anything.
 */
void contractEmitDefines(Buf *out, const ContractSpec *spec, const ContractResult *res);

/**
 * @brief Write the constructor that arms the synthesized memory wall, after the runtime.
 *
 * The wall is a `static` datum inside the runtime text, so the only place that can set it is
 * a function the translation unit defines after it. A constructor runs before `main`, hence
 * before the first allocation asks for the wall, and it disappears again when the contract
 * carried no memory budget.
 *
 * @param out   Buffer the generated C is being written to.
 * @param spec  Budgets from the command line.
 * @param cal   Calibration for converting resident bytes to managed bytes.
 * @param res   The solver's verdict.
 */
void contractEmitWall(Buf *out, const ContractSpec *spec, const ContractCalib *cal,
                      const ContractResult *res);

/**
 * @brief Render an infeasible contract as a diagnostic: the headline and the numbers to move.
 *
 * The solver has already decided; this only puts the verdict into words, and every number it
 * quotes is the same integer the verdict was made from (`M_min` to the byte, `P(1)` in both
 * picoseconds and nanoseconds).
 *
 * @param spec     Budgets from the command line.
 * @param cal      Constants to judge with.
 * @param res      The solver's verdict; its `status` must be `CONTRACT_INFEASIBLE`.
 * @param msg      Receives the headline.
 * @param msgCap   Capacity of `msg`.
 * @param note     Receives the note (what to change).
 * @param noteCap  Capacity of `note`.
 */
void contractDiagnostic(const ContractSpec *spec, const ContractCalib *cal,
                        const ContractResult *res, char *msg, size_t msgCap,
                        char *note, size_t noteCap);

/**
 * @brief Print the one-line summary (and, with `explain`, the whole derivation) to stderr.
 *
 * A build with a contract prints one `extc: [contract] ...` line so the promise the build
 * carries is visible without opening the generated C; `--explain-contract` adds the constants
 * in force and the three floors behind the verdict.
 *
 * @param spec  Budgets from the command line.
 * @param cal   Constants the contract was judged with.
 * @param res   The solver's verdict.
 */
void contractExplain(const ContractSpec *spec, const ContractCalib *cal, const ContractResult *res);

#endif /* EXTC_CONTRACT_H */
