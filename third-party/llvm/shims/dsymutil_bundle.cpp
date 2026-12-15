// What llvm/tools/dsymutil/CFBundle.cpp gives on every system but macOS, where reading an app
// bundle's Info.plist needs CoreFoundation: the defaults, as for a program in no bundle
#include "CFBundle.h"

namespace llvm::dsymutil {

CFBundleInfo getBundleInfo(StringRef) { return {}; }

} // namespace llvm::dsymutil
