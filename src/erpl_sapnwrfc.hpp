// Include guard wrapper for erpl-proto's sapnwrfc.h: its trailer (strlenU,
// mallocU, cU, typed accessors) lives outside `#endif /* SAPNWRFC_H */`, so
// including it twice in one translation unit causes redefinition errors.
#pragma once

#include "sapnwrfc.h"
