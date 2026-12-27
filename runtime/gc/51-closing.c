/* ---- Closing queue (EXTC_RC_FREE_DEFER) ----
 * Detach each dead slab from its region and the ownership registry before transferring it to the free
 * queue. */
/* Queue one slab (already unlinked from the registry and detached from its region chain). Account one slab per step. */
__attribute__((unused)) static void extc_rc_fqPushOne(ExtcRcSlab *s) {
    int64_t b = extc_rc_fqSlabBytes(s);
    s->next = extc_rc_fqHead;
    extc_rc_fqHead = s;
    extc_rc_fqSlabs++;
    extc_rc_fqBytes += b;
    if (extc_rc_fqSlabs > extc_rc_fqMaxSlabs) extc_rc_fqMaxSlabs = extc_rc_fqSlabs;
    if (extc_rc_fqBytes > extc_rc_fqMaxBytes) extc_rc_fqMaxBytes = extc_rc_fqBytes;
}
