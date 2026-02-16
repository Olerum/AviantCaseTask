#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "src_controller/param_update.h"

std::vector<ParamInputRow> load_input_rows_from_web(
	const std::string& url,
	int64_t* out_fetch_completed_ms = nullptr);
