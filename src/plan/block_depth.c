#include "plan.h"

/* How many block levels one function can use at the same time.
 *
 * The answer sizes the `__extc_a` array, which is a fixed-length array on the
 * stack, so setting up the block arenas needs no allocation.
 */
int blkMaxLevel(Stmt *s);

/**
 * @brief Return the deepest block level inside a block.
 *
 * @param block  The block statement; when it is `NULL` or not `ST_BLOCK` the result equals
 *               `blkMaxLevel(block)`, that is, 0.
 * @return       The deepest level reached inside the block, not counting the level the block adds
 *               itself; 0 when there is no block.
 */
int blkMaxOfBlock(Stmt *block) {
    int m = 0;
    if (!block || block->kind != ST_BLOCK) return blkMaxLevel(block);
    for (size_t i = 0; i < block->u.block.stmts.len; i++) {
        /* One call per statement, into a local: calling `blkMaxLevel` twice (once to compare,
         * once to assign) doubles the work at **every** level, so n nested blocks cost 2^n. */
        int d = blkMaxLevel(*(Stmt **)vecAt(&block->u.block.stmts, i));
        if (d > m) m = d;
    }
    return m;
}
/**
 * @brief Return the deepest block level reached inside one statement.
 *
 * A block counts as one level, and the loops, conditionals and `match` inside it add their own, so
 * the result is the number of arena slots the enclosing function needs (it decides the length of
 * `__extc_a`).
 *
 * @param s  The statement; 0 when it is NULL.
 * @return   `1 + blkMaxOfBlock(s)` for a block; the maximum of the branches for `if`/`match`; a
 *           `while` whose condition allocates space one level more than its body block.
 */
int blkMaxLevel(Stmt *s) {
    if (!s) return 0;
    switch (s->kind) {
    case ST_BLOCK: return 1 + blkMaxOfBlock(s);
    case ST_IF: {
        int a = 1 + blkMaxOfBlock(s->u.ifs.thenBody);
        int b = s->u.ifs.elseBody
                  ? 1 + (s->u.ifs.elseBody->kind == ST_BLOCK
                           ? blkMaxOfBlock(s->u.ifs.elseBody)
                           : blkMaxLevel(s->u.ifs.elseBody))
                  : 0;
        return a > b ? a : b;
    }
    case ST_WHILE:
        /* A condition that allocates gets a level of its own (see the emitter), so that shape
         * needs one more than the body's own block. */
        return (planCondAllocs(s) ? 2 : 1) + blkMaxOfBlock(s->u.whiles.body);
    /* `d.run { ... }` opens a block and `genStmtInner` emits its body through `genBlockBody`,
     * which takes one arena level; the count has to include that level, or `__extc_a[maxLv + 1]`
     * is too small for the `&__extc_a[k+1]` the body uses. */
    case ST_DOMAIN: return 1 + blkMaxOfBlock(s->u.domain_.body);
    /* A nursery opens a block for the same reason: its body is emitted one arena level down. */
    case ST_NURSERY: return 1 + blkMaxOfBlock(s->u.nursery_.body);
    case ST_MATCH: {
        int m = 0;
        for (size_t i = 0; i < s->u.match.arms.len; i++) {
            MatchArm *a = *(MatchArm **)vecAt(&s->u.match.arms, i);
            int d = 1 + blkMaxOfBlock(a->body);
            if (d > m) m = d;
        }
        return m;
    }
    default: return 0;
    }
}
