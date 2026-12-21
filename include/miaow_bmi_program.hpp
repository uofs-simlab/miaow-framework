#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include <caf/config_value.hpp>

namespace miaow {

/// Zero-based program input. Omitting the count selects the rest of the array.
struct BmiInput {
    std::size_t index_;
    std::size_t offset_{0};
    std::optional<std::size_t> count_{};
};

/// Write a complete variable from a program input or a literal numeric vector.
struct BmiSetValue {
    std::string name_;
    std::variant<BmiInput, caf::config_value::list> values_;

    BmiSetValue() = default;
    BmiSetValue(std::string name, BmiInput input)
        : name_(std::move(name)), values_(input) {}

    template <class Value>
    BmiSetValue(std::string name, const std::vector<Value>& values)
        : name_(std::move(name)),
          values_(caf::config_value::list(values.begin(), values.end())) {}
};

/// Advance the model by one time step.
struct BmiUpdate {};

/// Append a complete variable to the program output.
struct BmiGetValue {
    std::string name_;
};

/// Append elements in the order given by literal indices or an integer input.
struct BmiGetValueAtIndices {
    std::string name_;
    std::variant<BmiInput, std::vector<int>> indices_;
};

/// One operation in a serial BMI program.
using BmiInstruction =
    std::variant<BmiSetValue, BmiUpdate, BmiGetValue, BmiGetValueAtIndices>;

/// Instructions executed in order as one task on an initialized model.
using BmiProgram = std::vector<BmiInstruction>;

// CAF transports the same typed instructions to a subprocess.
template <class Inspector> bool inspect(Inspector& f, BmiInput& input) {
    return f.object(input).fields(f.field("index", input.index_),
                                  f.field("offset", input.offset_),
                                  f.field("count", input.count_));
}

template <class Inspector> bool inspect(Inspector& f, BmiSetValue& op) {
    return f.object(op).fields(f.field("name", op.name_), f.field("values", op.values_));
}

template <class Inspector> bool inspect(Inspector& f, BmiUpdate& op) {
    return f.object(op).fields();
}

template <class Inspector> bool inspect(Inspector& f, BmiGetValue& op) {
    return f.object(op).fields(f.field("name", op.name_));
}

template <class Inspector> bool inspect(Inspector& f, BmiGetValueAtIndices& op) {
    return f.object(op).fields(f.field("name", op.name_), f.field("indices", op.indices_));
}

} // namespace miaow
