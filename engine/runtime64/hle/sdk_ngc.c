// nn::ngc::ProfanityFilter without its word list (Super Mario Party).
//
// The filter mounts system data 0100000000000823 (NgWord2, tools/unpack/fwsysdata.py extracts it from the user's
// firmware into data/sysdata). nn::fs aborts on a system data archive that isn't there, so where it can't be had
// (firmware 21's copy needs master_key_14) these stand in: Initialize succeeds and nothing is ever flagged or masked.
// Not equivalent code - a behaviour of its own - so marked by name for the titles that need it, never by hash.
// Layouts: switchbrew / the SDK's ngc.h (this in x0; the check result array has one Bit32 per word).
#include "sdk_hle.h"

// Result ProfanityFilter::Initialize(void *work, size_t size)
// HLE[smp]: _ZN2nn3ngc15ProfanityFilter10InitializeEPvm
void hle__ZN2nn3ngc15ProfanityFilter10InitializeEPvm(Cpu *c) {
    c->x[0] = 0;
}

// Result ProfanityFilter::Initialize(void *work, size_t size, bool check_desired_language)
// HLE[smp]: _ZN2nn3ngc15ProfanityFilter10InitializeEPvmb
void hle__ZN2nn3ngc15ProfanityFilter10InitializeEPvmb(Cpu *c) {
    c->x[0] = 0;
}

// Result ProfanityFilter::Finalize()
// HLE[smp]: _ZN2nn3ngc15ProfanityFilter8FinalizeEv
void hle__ZN2nn3ngc15ProfanityFilter8FinalizeEv(Cpu *c) {
    c->x[0] = 0;
}

// int ProfanityFilter::GetContentVersion()
// HLE[smp]: _ZN2nn3ngc15ProfanityFilter17GetContentVersionEv
void hle__ZN2nn3ngc15ProfanityFilter17GetContentVersionEv(Cpu *c) {
    c->x[0] = 0;
}

// Result CheckProfanityWords(Bit32 *results, Bit32 patterns, const T **words, size_t count): no word matches
static void check_clean(Cpu *c) {
    uint32_t *out = c->x[1] ? G(uint32_t, c->x[1]) : NULL;
    for (uint64_t i = 0; out && i < c->x[4]; i++) out[i] = 0;
    c->x[0] = 0;
}

// HLE[smp]: _ZN2nn3ngc15ProfanityFilter19CheckProfanityWordsEPjjPPKcm
void hle__ZN2nn3ngc15ProfanityFilter19CheckProfanityWordsEPjjPPKcm(Cpu *c) { check_clean(c); }
// HLE[smp]: _ZN2nn3ngc15ProfanityFilter19CheckProfanityWordsEPjjPPKtm
void hle__ZN2nn3ngc15ProfanityFilter19CheckProfanityWordsEPjjPPKtm(Cpu *c) { check_clean(c); }
// HLE[smp]: _ZN2nn3ngc15ProfanityFilter19CheckProfanityWordsEPjjPPKDsm
void hle__ZN2nn3ngc15ProfanityFilter19CheckProfanityWordsEPjjPPKDsm(Cpu *c) { check_clean(c); }

// Result MaskProfanityWordsInText(int *masked_count, T *text, Bit32 patterns): the text stays as it is
static void mask_none(Cpu *c) {
    if (c->x[1]) *G(int32_t, c->x[1]) = 0;
    c->x[0] = 0;
}

// HLE[smp]: _ZN2nn3ngc15ProfanityFilter24MaskProfanityWordsInTextEPiPcj
void hle__ZN2nn3ngc15ProfanityFilter24MaskProfanityWordsInTextEPiPcj(Cpu *c) { mask_none(c); }
// HLE[smp]: _ZN2nn3ngc15ProfanityFilter24MaskProfanityWordsInTextEPiPtj
void hle__ZN2nn3ngc15ProfanityFilter24MaskProfanityWordsInTextEPiPtj(Cpu *c) { mask_none(c); }
// HLE[smp]: _ZN2nn3ngc15ProfanityFilter24MaskProfanityWordsInTextEPiPDsj
void hle__ZN2nn3ngc15ProfanityFilter24MaskProfanityWordsInTextEPiPDsj(Cpu *c) { mask_none(c); }
