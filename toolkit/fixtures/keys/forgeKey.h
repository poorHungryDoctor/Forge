// The macros a codebase defines for forge keys (keys design, "The contract" and "Objects and handles").
#if defined(__clang__) && defined(FORGE_KEYS)
#define FORGE_KEY(source) __attribute__((annotate("forge.keys:" source)))
#define FORGE_OBJECT(source) __attribute__((annotate("forge.keys.object:" source)))
#define FORGE_PARAMETER_OF(n) __attribute__((annotate("forge.keys.parameterOf:" #n)))
#else
#define FORGE_KEY(source)
#define FORGE_OBJECT(source)
#define FORGE_PARAMETER_OF(n)
#endif
