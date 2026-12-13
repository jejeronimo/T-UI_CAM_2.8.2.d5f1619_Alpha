#pragma once
// T-UI compatibility shim: upstream device-ui moved SdCard.h to filesystem/SdCard.h.
// The T-UI apps (Gallery, Lua, Mail, Notes, Snake, ...) still include the old path.
#include "filesystem/SdCard.h"
