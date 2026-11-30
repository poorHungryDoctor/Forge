// The whole attribute is spelled here, in a directory with its own sets.json, so the schema path
// must come from where MODE_KEY is used and not from where it is spelled.
#ifdef FORGE_KEYS
#define MODE_KEY __attribute__((annotate("forge.keys:sets.json#/mode")))
#else
#define MODE_KEY
#endif
