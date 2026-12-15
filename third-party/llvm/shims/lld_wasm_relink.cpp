// wasm-ld marks LTO done in a static its context reset leaves set, which fails every later LTO link
#include "InputFiles.h"

extern "C" void ghoti_lld_wasm_allow_lto() { lld::wasm::BitcodeFile::doneLTO = false; }
