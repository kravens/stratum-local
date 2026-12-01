file(READ "${INPUT}" CONTENT)
file(WRITE "${OUTPUT}"
"#pragma once
#include <string_view>

namespace stratum_local {
inline constexpr std::string_view kWebDashboardHtml = R\"SL_WEB_HTML(${CONTENT})SL_WEB_HTML\";
} // namespace stratum_local
")
