#pragma once
#include <string>
#include "core/value.hpp"

namespace el {

// escape=true → prin1, false → princ
void print_object(std::string& out, Value obj, bool escape);
Value prin1_to_string(Value obj, bool noescape);
std::string float_to_string(double d);
void write_output(Value printcharfun, std::string_view text, bool multibyte);

}  // namespace el
