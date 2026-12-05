// The macros a codebase defines for forge keys (keys design, "The contract", "Objects and handles"
// and "Class key sets").
#if defined(__clang__) && defined(FORGE_KEYS)
#define FORGE_KEY(source) __attribute__((annotate("forge.keys:" source)))
#define FORGE_OBJECT(source) __attribute__((annotate("forge.keys.object:" source)))
#define FORGE_PARAMETER_OF(n) __attribute__((annotate("forge.keys.parameterOf:" #n)))
#define FORGE_KEY_SET(source) __attribute__((annotate("forge.keys.class:" source)))
#define FORGE_CLASS_KEY __attribute__((annotate("forge.keys.classKey")))
#else
#define FORGE_KEY(source)
#define FORGE_OBJECT(source)
#define FORGE_PARAMETER_OF(n)
#define FORGE_KEY_SET(source)
#define FORGE_CLASS_KEY
#endif
