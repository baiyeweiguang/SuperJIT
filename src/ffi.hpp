#pragma once
#include "runtime.hpp"
namespace sj {
Value foreign_call(Runtime&, const Foreign&, Args, const Module&);
}
