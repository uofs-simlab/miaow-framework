#pragma once

#include <cstddef>
#include <initializer_list>
#include <memory>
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

/// Write one value per index, in the order supplied by the caller.
struct BmiSetValueAtIndices {
    std::string name_;
    std::variant<BmiInput, std::vector<int>> indices_;
    std::variant<BmiInput, caf::config_value::list> values_;

    BmiSetValueAtIndices() = default;
    BmiSetValueAtIndices(std::string name, std::variant<BmiInput, std::vector<int>> indices,
                         BmiInput input)
        : name_(std::move(name)), indices_(std::move(indices)), values_(input) {}

    template <class Value>
    BmiSetValueAtIndices(std::string name, std::variant<BmiInput, std::vector<int>> indices,
                         const std::vector<Value>& values)
        : name_(std::move(name)), indices_(std::move(indices)),
          values_(caf::config_value::list(values.begin(), values.end())) {}
};

/// One operation in a serial BMI program.
using BmiInstruction = std::variant<BmiSetValue, BmiUpdate, BmiGetValue,
                                    BmiGetValueAtIndices, BmiSetValueAtIndices>;

/// Immutable instructions executed in order as one task on an initialized model.
/// Copies share their instructions and retain the same cache identity.
class BmiProgram {
  public:
    BmiProgram(std::initializer_list<BmiInstruction> instructions)
        : BmiProgram(std::vector<BmiInstruction>(instructions)) {}

    BmiProgram(std::vector<BmiInstruction> instructions = {})
        : instructions_(std::make_shared<const std::vector<BmiInstruction>>(
              std::move(instructions))) {}

    const std::vector<BmiInstruction>& instructions() const {
        return *instructions_;
    }

  private:
    friend BmiProgram cache_on_first_use(BmiProgram);
    friend class Job;

    std::shared_ptr<const std::vector<BmiInstruction>> instructions_;
    bool cache_on_first_use_{false};
};

/// Cache the instructions after the first successful execution when the simulation
/// unit runs in a different process from the job actor. This has no effect when
/// they share a process.
inline BmiProgram cache_on_first_use(BmiProgram program) {
    program.cache_on_first_use_ = true;
    return program;
}

// CAF transports the same typed instructions across processes.
template <class Inspector> bool inspect(Inspector& f, BmiProgram& program) {
    auto get = [&]() -> const auto& {
        return program.instructions();
    };
    auto set = [&](std::vector<BmiInstruction> instructions) {
        program = std::move(instructions);
    };
    return f.object(program).fields(f.field("instructions", get, set));
}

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

template <class Inspector> bool inspect(Inspector& f, BmiSetValueAtIndices& op) {
    return f.object(op).fields(f.field("name", op.name_), f.field("indices", op.indices_),
                               f.field("values", op.values_));
}

} // namespace miaow
