// clang-tidy's ClangTidyForceLinker.h names an anchor in every check module, built or not.
// These stand in for the modules ClangBuilder leaves out.

namespace clang::tidy {

volatile int AbseilModuleAnchorSource = 0;
volatile int AlteraModuleAnchorSource = 0;
volatile int AndroidModuleAnchorSource = 0;
volatile int BoostModuleAnchorSource = 0;
volatile int CERTModuleAnchorSource = 0;
volatile int ConcurrencyModuleAnchorSource = 0;
volatile int CppCoreGuidelinesModuleAnchorSource = 0;
volatile int DarwinModuleAnchorSource = 0;
volatile int FuchsiaModuleAnchorSource = 0;
volatile int LinuxKernelModuleAnchorSource = 0;
volatile int LLVMModuleAnchorSource = 0;
volatile int LLVMLibcModuleAnchorSource = 0;
volatile int ObjCModuleAnchorSource = 0;
volatile int OpenMPModuleAnchorSource = 0;
volatile int ZirconModuleAnchorSource = 0;

} // namespace clang::tidy
