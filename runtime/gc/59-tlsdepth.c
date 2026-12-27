/* ---- Owner depth of the thread-local arena [rt:tlsdepth] ------------------------------------------------
 *
 * Every allocation on a parallel::run worker chain goes through extc_tls_arena (the thread-local arena), and the whole chain shares one
 * region. Who may trigger a sweep on that region? The worker entry frame -- its only caller is the C runtime (there are no live references
 * in an outer extC frame), so its static root table at statement boundaries is a complete seed set. Inner frames' root tables cannot see the calling frame's live
 * references and can only record an owed reclaim, settled by the owner at its own call site (isomorphic to subset B of the home arena). The depth is
 * maintained by codegen in the prologue/epilogue of every worker chain: the entry frame reads 0, so it is the owner. One copy per thread; trap/exit
 * end the process directly, so no compensation is needed. */
static _Thread_local int32_t extc_rc_tlsDepth __attribute__((unused));
