// dsymutil's CFBundle.cpp off macOS, which has no CoreFoundation: a program in no bundle
#include "CFBundle.h"

namespace llvm::dsymutil {

CFBundleInfo getBundleInfo(StringRef) { return {}; }

} // namespace llvm::dsymutil
