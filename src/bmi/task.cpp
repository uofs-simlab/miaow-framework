#include "bmi/internal.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <exception>
#include <filesystem>
#include <limits>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace miaow {

namespace {

// Read a complete variable or selected indices into a copied list of its native type
template <class Value>
void get_value(bmi_api::Bmi& model, const std::string& name,
               caf::config_value::list& output, std::vector<int>* indices) {
    const int item_size = model.GetVarItemsize(name);
    const int byte_count = model.GetVarNbytes(name);
    if (item_size != sizeof(Value) || byte_count < 0 || byte_count % item_size != 0) {
        throw std::runtime_error("variable metadata does not match its native type");
    }
    const std::size_t count =
        indices ? indices->size() : static_cast<std::size_t>(byte_count / item_size);
    std::vector<Value> values(count);
    if (indices) {
        model.GetValueAtIndices(name, values.data(), indices->data(),
                                static_cast<int>(indices->size()));
    } else {
        model.GetValue(name, values.data());
    }
    if (output.empty()) {
        output.reserve(values.size());
    }
    for (Value value : values) {
        if constexpr (std::is_integral_v<Value>) {
            output.emplace_back(static_cast<caf::config_value::integer>(value));
        } else {
            output.emplace_back(static_cast<double>(value));
        }
    }
}

// Convert to the native BMI type for both whole-variable and indexed writes.
template <class Value>
void set_value(bmi_api::Bmi& model, const std::string& name,
               std::span<const caf::config_value> input, std::vector<int>* indices) {
    const int item_size = model.GetVarItemsize(name);
    const int byte_count = model.GetVarNbytes(name);
    if (item_size != sizeof(Value) || byte_count < 0 || byte_count % item_size != 0) {
        throw std::runtime_error("variable metadata does not match its native type");
    }
    const std::size_t count =
        indices ? indices->size() : static_cast<std::size_t>(byte_count / item_size);
    std::vector<Value> values(count);
    if (input.size() != values.size()) {
        throw std::runtime_error(indices ? "value count does not match the index count"
                                         : "value count does not match the variable size");
    }
    for (std::size_t index = 0; index < values.size(); ++index) {
        if constexpr (std::is_integral_v<Value>) {
            const caf::config_value::integer value =
                caf::get<caf::config_value::integer>(input[index]);
            if (value < std::numeric_limits<Value>::lowest() ||
                value > std::numeric_limits<Value>::max()) {
                throw std::runtime_error("integer value is outside the native type range");
            }
            values[index] = static_cast<Value>(value);
        } else {
            const double value = caf::get<double>(input[index]);
            if constexpr (std::same_as<Value, float>) {
                if (std::isfinite(value) && (value < std::numeric_limits<float>::lowest() ||
                                             value > std::numeric_limits<float>::max())) {
                    throw std::runtime_error("real value is outside the native type range");
                }
            }
            values[index] = static_cast<Value>(value);
        }
    }
    if (indices) {
        model.SetValueAtIndices(name, indices->data(), static_cast<int>(count),
                                values.data());
    } else {
        model.SetValue(name, values.data());
    }
}

// Select the same native types for individual calls and program instructions.
void with_variable_type(bmi_api::Bmi& model, const std::string& name, auto apply) {
    const std::string type = model.GetVarType(name);
    if (type == "double") {
        apply.template operator()<double>();
    } else if (type == "float") {
        apply.template operator()<float>();
    } else if (type == "int") {
        apply.template operator()<int>();
    } else {
        throw std::runtime_error("unsupported BMI variable type '" + type + "'");
    }
}

void read_variable(bmi_api::Bmi& model, const std::string& name,
                   caf::config_value::list& output, std::vector<int>* indices = nullptr) {
    with_variable_type(model, name, [&]<class Value> {
        get_value<Value>(model, name, output, indices);
    });
}

void write_variable(bmi_api::Bmi& model, const std::string& name,
                    std::span<const caf::config_value> input,
                    std::vector<int>* indices = nullptr) {
    with_variable_type(model, name,
                       [&]<class Value> { set_value<Value>(model, name, input, indices); });
}

// Borrow slices until the call returns.
std::span<const caf::config_value> input_values(std::span<const caf::config_value> inputs,
                                                BmiInput input) {
    if (input.index_ >= inputs.size()) {
        throw std::out_of_range("sequence slice input is outside the task arguments");
    }
    const auto& values = caf::get<caf::config_value::list>(inputs[input.index_]);
    if (input.offset_ > values.size() || input.count_ > values.size() - input.offset_) {
        throw std::out_of_range("sequence slice is outside its input array");
    }
    return std::span{values}.subspan(input.offset_,
                                     input.count_.value_or(std::dynamic_extent));
}

std::span<const caf::config_value>
setter_values(std::span<const caf::config_value> inputs,
              const std::variant<BmiInput, caf::config_value::list>& values) {
    if (const auto* input = std::get_if<BmiInput>(&values)) {
        return input_values(inputs, *input);
    }
    return std::get<caf::config_value::list>(values);
}

// BMI takes a mutable index buffer even for literal indices in an immutable program.
std::vector<int> program_indices(std::span<const caf::config_value> inputs,
                                 const std::variant<BmiInput, std::vector<int>>& indices) {
    if (const auto* literal = std::get_if<std::vector<int>>(&indices)) {
        return *literal;
    }
    const auto values = input_values(inputs, std::get<BmiInput>(indices));
    std::vector<int> result;
    result.reserve(values.size());
    for (const caf::config_value& value : values) {
        const caf::expected<int> index = caf::get_as<int>(value);
        if (!index) {
            throw std::runtime_error(caf::to_string(index.error()));
        }
        result.push_back(*index);
    }
    return result;
}

void execute_program(bmi_api::Bmi& model, const BmiProgram& program,
                     std::span<const caf::config_value> inputs,
                     caf::config_value::list& output, std::string_view& operation) {
    for (const BmiInstruction& instruction : program.instructions()) {
        if (const auto* setter = std::get_if<BmiSetValue>(&instruction)) {
            operation = "set_value";
            write_variable(model, setter->name_, setter_values(inputs, setter->values_));
        } else if (const auto* indexed = std::get_if<BmiSetValueAtIndices>(&instruction)) {
            operation = "set_value_at_indices";
            std::vector<int> indices = program_indices(inputs, indexed->indices_);
            write_variable(model, indexed->name_, setter_values(inputs, indexed->values_),
                           &indices);
        } else if (std::holds_alternative<BmiUpdate>(instruction)) {
            operation = "update";
            model.Update();
        } else if (const auto* getter = std::get_if<BmiGetValue>(&instruction)) {
            operation = "get_value";
            read_variable(model, getter->name_, output);
        } else {
            operation = "get_value_at_indices";
            const auto& read = std::get<BmiGetValueAtIndices>(instruction);
            std::vector<int> indices = program_indices(inputs, read.indices_);
            read_variable(model, read.name_, output, &indices);
        }
    }
}

// Seconds per unit reported by the model clock
double seconds_per_time_unit(std::string_view raw_units) {
    std::string units(raw_units);
    const auto not_space = [](unsigned char ch) { return !std::isspace(ch); };
    units.erase(units.begin(), std::find_if(units.begin(), units.end(), not_space));
    units.erase(std::find_if(units.rbegin(), units.rend(), not_space).base(), units.end());
    std::transform(units.begin(), units.end(), units.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    if (units == "s" || units == "sec" || units == "second" || units == "seconds") {
        return 1.0;
    }
    if (units == "min" || units == "minute" || units == "minutes") {
        return 60.0;
    }
    if (units == "h" || units == "hr" || units == "hour" || units == "hours") {
        return 3600.0;
    }
    if (units == "d" || units == "day" || units == "days") {
        return 86400.0;
    }
    throw std::runtime_error("BMI error: unsupported time units '" + units + "'");
}

// One task owns the complete lifecycle; forcing and scientific output belong to the model
TaskResult run_model(bmi_api::Bmi& model, const std::string& init_config,
                     double tolerance_seconds) {
    bool needs_finalization = false;
    std::size_t completed_updates = 0;
    try {
        if (!std::isfinite(tolerance_seconds) || tolerance_seconds < 0.0) {
            throw std::runtime_error(
                "BMI error: time_step_tolerance_seconds must be finite and non-negative");
        }
        model.Initialize(init_config);
        needs_finalization = true;

        // Compare times in the model's units while keeping the public tolerance in seconds
        const double tolerance =
            tolerance_seconds / seconds_per_time_unit(model.GetTimeUnits());
        const double time_step = model.GetTimeStep();
        if (!std::isfinite(time_step) || time_step <= 0.0) {
            throw std::runtime_error("BMI error: time step must be finite and positive");
        }
        if (tolerance >= time_step / 2.0) {
            throw std::runtime_error("BMI error: time_step_tolerance_seconds must be less "
                                     "than half the time step");
        }

        // Check current and end times for validity and consistency
        const double end_time = model.GetEndTime();
        if (!std::isfinite(end_time)) {
            throw std::runtime_error("BMI error: end time must be finite");
        }
        double current_time = model.GetCurrentTime();
        if (!std::isfinite(current_time)) {
            throw std::runtime_error("BMI error: current time must be finite");
        }
        double remaining_time = end_time - current_time;
        if (remaining_time < -tolerance) {
            throw std::runtime_error("BMI error: current time is later than the end time");
        }

        // Main update loop: continue until the remaining time is within the tolerance
        while (remaining_time > tolerance) {
            model.Update();
            ++completed_updates;
            current_time = model.GetCurrentTime();
            if (!std::isfinite(current_time)) {
                throw std::runtime_error("BMI error: current time must be finite");
            }
            remaining_time = end_time - current_time;
        }
        if (remaining_time < -tolerance) {
            throw std::runtime_error("BMI error: update passed the end time");
        }

        // Attempt finalization once, including when the model reports a failure
        needs_finalization = false;
        model.Finalize();
    } catch (...) {
        TaskResult result = make_failed_task_result(std::current_exception(), "BMI error");
        result.record_.message_ += " (updates: " + std::to_string(completed_updates) + ")";
        if (needs_finalization) {
            try {
                model.Finalize();
            } catch (...) {
                result.record_.message_ +=
                    " | " +
                    make_failed_task_result(std::current_exception(), "BMI finalize error")
                        .record_.message_;
            }
        }
        return result;
    }

    return TaskResult{TaskStatus::succeeded, "BMI workflow complete (updates: " +
                                                 std::to_string(completed_updates) + ")"};
}

} // namespace

// Resolve the worker in a source-tree build or an installed package
std::string bmi_subprocess_executable_path() {
    const std::filesystem::path build_executable{MIAOW_SUBPROCESS_PATH};
    if (std::filesystem::exists(build_executable)) {
        return build_executable.string();
    }
    const std::filesystem::path installed_executable{MIAOW_INSTALLED_SUBPROCESS_PATH};
    if (std::filesystem::exists(installed_executable)) {
        return installed_executable.string();
    }
    throw std::runtime_error("bundled BMI subprocess executable was not found");
}

TaskExecutorId TaskExecutorRegistry::add_bmi_subprocess(DynamicBmiBackend backend,
                                                        std::string plugin_path,
                                                        std::string scheduler_policy,
                                                        std::size_t scheduler_threads,
                                                        std::string worker_path) {
    if (worker_path.empty()) {
        worker_path = bmi_subprocess_executable_path();
    }
    return register_subprocess(
        {std::move(worker_path),
         std::move(scheduler_policy),
         scheduler_threads,
         {backend == DynamicBmiBackend::cpp ? "cpp" : "fortran", std::move(plugin_path)}});
}

BmiTaskExecutor::BmiTaskExecutor(ModelFactory model_factory)
    : model_factory_{std::move(model_factory)} {}

BmiTaskExecutor::~BmiTaskExecutor() {
    if (model_) {
        try {
            model_->Finalize();
        } catch (...) {
            // Explicit finalize tasks report errors; destruction only releases state
        }
    }
}

caf::result<TaskResult> BmiTaskExecutor::execute(const Task& task) {
    std::string_view instruction;
    try {
        // Validate model state before dispatching the selected operation
        const bool creates_model =
            task.operation_ == "run" || task.operation_ == "initialize";
        const bool has_program = task.program_ || task.program_id_;
        const bool uses_retained_model =
            has_program || task.operation_ == "update_until" ||
            task.operation_ == "update" || task.operation_ == "get_current_time" ||
            task.operation_ == "get_value" || task.operation_ == "get_value_at_indices" ||
            task.operation_ == "set_value" || task.operation_ == "finalize";

        // if the operation creates a model, ensure no model is already retained
        if (creates_model && model_) {
            return make_failed_task_result("model is already initialized", "BMI error");
        }

        // If the operation uses a retained model, ensure a model is already retained
        if (uses_retained_model && !model_) {
            return make_failed_task_result("model is not initialized", "BMI error");
        }

        // If the model failed, it can be used only for finalization
        if (uses_retained_model && task.operation_ != "finalize" && model_failed_) {
            return make_failed_task_result(
                "model must be finalized after a failed BMI call", "BMI error");
        }

        // Static and dynamic models take the same initialization path.
        if (creates_model) {
            const std::string init_config =
                task.args_.empty() ? std::string{} : caf::get<std::string>(task.args_[0]);
            std::unique_ptr<bmi_api::Bmi> model = model_factory_();
            if (task.operation_ == "run") {
                const double tolerance_seconds =
                    task.args_.size() > 1 ? caf::get<double>(task.args_[1])
                                          : default_bmi_time_step_tolerance_seconds;
                return run_model(*model, init_config, tolerance_seconds);
            }

            // Convert and destroy plugin exceptions before releasing the model
            try {
                model->Initialize(init_config);
            } catch (...) {
                return make_failed_task_result(std::current_exception(), "BMI error");
            }
            model_ = std::move(model);
            return TaskResult{TaskStatus::succeeded, {}};
        }

        // Model update operation
        if (task.operation_ == "update") {
            model_->Update();
            return TaskResult{TaskStatus::succeeded, {}};
        }

        if (has_program) {
            const BmiProgram& program =
                task.program_ ? *task.program_ : cached_programs_.at(*task.program_id_);
            caf::config_value::list output;
            execute_program(*model_, program, task.args_, output, instruction);
            if (task.program_ && task.program_id_) {
                cached_programs_.insert_or_assign(*task.program_id_, program);
            }
            return TaskResult{TaskStatus::succeeded,
                              {},
                              caf::config_value{std::move(output)}};
        }

        // Update model until target time operation
        if (task.operation_ == "update_until") {
            model_->UpdateUntil(caf::get<double>(task.args_.at(0)));
            return TaskResult{TaskStatus::succeeded, {}};
        }

        // Get current model time operation
        if (task.operation_ == "get_current_time") {
            return TaskResult{TaskStatus::succeeded,
                              {},
                              caf::config_value{model_->GetCurrentTime()}};
        }

        // Get model variable value operation
        if (task.operation_ == "get_value" || task.operation_ == "get_value_at_indices") {
            const std::string& name = caf::get<std::string>(task.args_.at(0));
            std::vector<int> indices;
            std::vector<int>* selected_indices = nullptr;
            if (task.operation_ == "get_value_at_indices") {
                caf::expected<std::vector<int>> converted =
                    caf::get_as<std::vector<int>>(task.args_.at(1));
                if (!converted) {
                    throw std::runtime_error(caf::to_string(converted.error()));
                }
                indices = std::move(*converted);
                selected_indices = &indices;
            }
            caf::config_value::list output;
            read_variable(*model_, name, output, selected_indices);
            return TaskResult{TaskStatus::succeeded,
                              {},
                              caf::config_value{std::move(output)}};
        }

        // Set model variable value operation
        if (task.operation_ == "set_value") {
            const std::string& name = caf::get<std::string>(task.args_.at(0));
            write_variable(*model_, name,
                           caf::get<caf::config_value::list>(task.args_.at(1)));
            return TaskResult{TaskStatus::succeeded, {}};
        }

        // Model finalization operation
        if (task.operation_ == "finalize") {
            // Release ownership before calling Finalize so failure is not retried
            std::unique_ptr<bmi_api::Bmi> model = std::move(model_);
            model_failed_ = false;
            cached_programs_.clear();
            // Convert and destroy plugin exceptions before releasing the model
            try {
                model->Finalize();
            } catch (...) {
                return make_failed_task_result(std::current_exception(), "BMI error");
            }
            return TaskResult{TaskStatus::succeeded, {}};
        }

        // Unsupported operation handling
        return make_failed_task_result("unsupported operation '" + task.operation_ + "'",
                                       "BMI error");
    } catch (...) {
        // A failed model call permits cleanup but no further updates or queries
        model_failed_ = model_ != nullptr;
        const std::string prefix =
            instruction.empty() ? "BMI error"
                                : "sequence/" + std::string(instruction) + ": BMI error";
        return make_failed_task_result(std::current_exception(), prefix);
    }
}

DynamicBmiTaskExecutor::DynamicBmiTaskExecutor(DynamicBmiBackend backend,
                                               std::string plugin_path)
    : BmiTaskExecutor{[backend, plugin_path = std::move(plugin_path)] {
          return std::make_unique<DynamicBmiModel>(backend, plugin_path);
      }} {}

} // namespace miaow
