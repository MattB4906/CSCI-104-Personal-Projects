// Re-exports UrlCommand symbols from wakedeck_engine into wakedeck::app.
#pragma once

#include "engine/UrlCommand.h"

namespace wakedeck::app {

using wakedeck::UrlAction;
using wakedeck::UrlCommand;
using wakedeck::formatWakeDeckUrl;
using wakedeck::parseUrlAction;
using wakedeck::parseWakeDeckUrl;
using wakedeck::urlActionName;

}  // namespace wakedeck::app
