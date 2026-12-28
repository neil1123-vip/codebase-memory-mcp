// Vendored tree-sitter grammar: zsh
// Each grammar compiled as separate unit (conflicting static symbols).
#include "vendored/grammars/zsh/parser.c"
// Some parsers redefine extern for Windows exports. Keep it out of scanner headers.
#undef extern
#include "vendored/grammars/zsh/scanner.c"
