/* Port of src/zstd_lean.rs: the opt-in SEDSNET_ZSTD_LEAN flash reduction.
 *
 * SEDSnet calls zstd only through one-shot level-1 compression
 * (ZSTD_compress, or ZSTD_compress2 with level-1 parameters in the packet
 * arena) and plain frame decompression. Those paths never enable zstd's
 * long-distance matcher (zstd_ldm.c) and never set a target compressed-block
 * size (zstd_compress_superblock.c), but the compressor still references
 * both from runtime branches, so a static link keeps their code and tables.
 *
 * With SEDSNET_ZSTD_LEAN the build leaves those two zstd sources out of the
 * library (CMakeLists.txt) and this file defines the entry points they
 * provided. Every other zstd object is unchanged. Each definition behaves
 * exactly like zstd's for the disabled state SEDSnet always uses (no LDM,
 * empty external sequence store), so frames are byte-for-byte identical.
 * Reaching any other state means LDM, external sequences or a target block
 * size were requested, which this build cannot provide: that panics instead
 * of returning plausible but wrong data.
 *
 * Unlike upstream (which mirrors the structs in Rust), this file includes
 * zstd's own private headers, so the compiler checks every prototype. They
 * are still zstd internals: the version check below pins the verified
 * releases, as upstream's does. */
#include "compress/zstd_compress_superblock.h"
#include "compress/zstd_ldm.h"

#if ZSTD_VERSION_NUMBER != 10507 && ZSTD_VERSION_NUMBER != 10600
#error "zstd-lean stubs are verified against zstd 1.5.7 and 1.6.0 internals; re-check them for this zstd"
#endif

/* Defined in src/zstd_codec.cpp: the library's panic. */
void sedsnet_zstd_lean_excluded(void);

/* Workspace for LDM tables: zero while LDM is disabled. */
size_t ZSTD_ldm_getTableSize(ldmParams_t params) {
    if (params.enableLdm == ZSTD_ps_enable) sedsnet_zstd_lean_excluded();
    return 0;
}

/* Maximum LDM sequences per chunk: zero while LDM is disabled. */
size_t ZSTD_ldm_getMaxNbSeq(ldmParams_t params, size_t maxChunkSize) {
    (void)maxChunkSize;
    if (params.enableLdm == ZSTD_ps_enable) sedsnet_zstd_lean_excluded();
    return 0;
}

/* Called by zstd only once LDM is enabled. */
void ZSTD_ldm_adjustParameters(ldmParams_t* params, ZSTD_compressionParameters const* cParams) {
    (void)params;
    (void)cParams;
    sedsnet_zstd_lean_excluded();
}

/* Called by zstd only when loading a dictionary with LDM enabled. */
void ZSTD_ldm_fillHashTable(ldmState_t* state, const BYTE* ip, const BYTE* iend, ldmParams_t const* params) {
    (void)state;
    (void)ip;
    (void)iend;
    (void)params;
    sedsnet_zstd_lean_excluded();
}

/* Called by zstd only with LDM enabled. */
size_t ZSTD_ldm_generateSequences(ldmState_t* ldms, RawSeqStore_t* sequences, ldmParams_t const* params,
                                  void const* src, size_t srcSize) {
    (void)ldms;
    (void)sequences;
    (void)params;
    (void)src;
    (void)srcSize;
    sedsnet_zstd_lean_excluded();
    return 0;
}

/* Called by zstd only with LDM enabled or a non-empty external sequence
 * store. */
size_t ZSTD_ldm_blockCompress(RawSeqStore_t* rawSeqStore, ZSTD_MatchState_t* ms, SeqStore_t* seqStore,
                              U32 rep[ZSTD_REP_NUM], ZSTD_ParamSwitch_e useRowMatchFinder, void const* src,
                              size_t srcSize) {
    (void)rawSeqStore;
    (void)ms;
    (void)seqStore;
    (void)rep;
    (void)useRowMatchFinder;
    (void)src;
    (void)srcSize;
    sedsnet_zstd_lean_excluded();
    return 0;
}

/* Skips external sequences for a block too small to compress. zstd calls
 * this for every tiny block; with the empty store SEDSnet always has, zstd's
 * own loop does nothing. */
void ZSTD_ldm_skipSequences(RawSeqStore_t* rawSeqStore, size_t srcSize, U32 const minMatch) {
    (void)minMatch;
    if (srcSize > 0 && rawSeqStore->pos < rawSeqStore->size) sedsnet_zstd_lean_excluded();
}

/* Byte-granular variant used by the optimal parsers; with an empty store
 * zstd only clears posInSequence. */
void ZSTD_ldm_skipRawSeqStoreBytes(RawSeqStore_t* rawSeqStore, size_t nbBytes) {
    U32 const currPos = (U32)(rawSeqStore->posInSequence + nbBytes);
    if (currPos != 0 && rawSeqStore->pos < rawSeqStore->size) sedsnet_zstd_lean_excluded();
    rawSeqStore->posInSequence = 0;
}

/* Called by zstd only when a target compressed-block size is set. */
size_t ZSTD_compressSuperBlock(ZSTD_CCtx* zc, void* dst, size_t dstCapacity, void const* src, size_t srcSize,
                               unsigned lastBlock) {
    (void)zc;
    (void)dst;
    (void)dstCapacity;
    (void)src;
    (void)srcSize;
    (void)lastBlock;
    sedsnet_zstd_lean_excluded();
    return 0;
}
