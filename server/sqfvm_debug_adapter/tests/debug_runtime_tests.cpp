#include <fileio/default.h>
#include <operators/ops.h>
#include <parser/preprocessor/default.h>
#include <parser/sqf/sqf_parser.hpp>
#include <runtime/frame.h>
#include <runtime/runtime.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <thread>

namespace {
    class null_logger final : public Logger {
    public:
        void log(const LogMessageBase &) override {}
    };

    struct runtime_fixture {
        null_logger logger;
        sqf::runtime::runtime runtime;

        runtime_fixture() : runtime(logger, {}) {
            runtime.configuration().disable_networking = true;
            runtime.configuration().max_loop_iterations_in_unscheduled = std::numeric_limits<std::size_t>::max();
            runtime.fileio(std::make_unique<sqf::fileio::impl_default>(logger));
            runtime.parser_sqf(std::make_unique<sqf::parser::sqf::parser>(logger));
            runtime.parser_preprocessor(std::make_unique<sqf::parser::preprocessor::impl_default>(logger));
            sqf::operators::ops(runtime);
        }

        std::optional<sqf::runtime::instruction_set> parse(const std::string &source, const std::string &path) {
            auto preprocessed = runtime.parser_preprocessor().preprocess(runtime, source, {path, {}});
            if (!preprocessed)
                return std::nullopt;
            return runtime.parser_sqf().parse(runtime, *preprocessed, {path, {}});
        }

        void load(const sqf::runtime::instruction_set &instructions) {
            auto context = runtime.context_create().lock();
            context->push_frame(sqf::runtime::frame(runtime.default_value_scope(), instructions));
            (void) runtime.context_active();
        }
    };

    bool breakpoint_halts() {
        runtime_fixture fixture;
        auto instructions = fixture.parse("private _value = 0;\n_value = 1;\n_value = 2;", "breakpoint-test.sqf");
        if (!instructions || instructions->empty())
            return false;
        const auto second_line = std::find_if(instructions->begin(), instructions->end(), [](const auto &instruction) {
            return instruction->diag_info().line == 2;
        });
        if (second_line == instructions->end())
            return false;
        const auto location = (*second_line)->diag_info();
        fixture.load(*instructions);
        fixture.runtime.push_back({location.line, location.path.physical});
        fixture.runtime.execute(sqf::runtime::runtime::action::start);
        return fixture.runtime.runtime_state() == sqf::runtime::runtime::state::halted
               && fixture.runtime.last_breakpoint_hit().line() == location.line;
    }

    bool pause_is_observed() {
        runtime_fixture fixture;
        auto instructions = fixture.parse("while { true } do { private _value = 1; };", "pause-test.sqf");
        if (!instructions)
            return false;
        fixture.load(*instructions);
        std::thread worker([&] { fixture.runtime.execute(sqf::runtime::runtime::action::start); });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (fixture.runtime.runtime_state() != sqf::runtime::runtime::state::running
               && std::chrono::steady_clock::now() < deadline)
            std::this_thread::yield();
        fixture.runtime.request_halt();
        worker.join();
        return fixture.runtime.runtime_state() == sqf::runtime::runtime::state::halted;
    }

    bool pathinfo_compares_all_fields() {
        using pathinfo = sqf::runtime::fileio::pathinfo;
        const pathinfo original{std::string{"physical"}, std::string{"inside-pbo"}, std::string{"/virtual"}};
        return original == pathinfo{std::string{"physical"}, std::string{"inside-pbo"}, std::string{"/virtual"}}
               && original != pathinfo{std::string{"other"}, std::string{"inside-pbo"}, std::string{"/virtual"}}
               && original != pathinfo{std::string{"physical"}, std::string{"other"}, std::string{"/virtual"}}
               && original != pathinfo{std::string{"physical"}, std::string{"inside-pbo"}, std::string{"/other"}};
    }

    bool automatic_pbo_prefix_mapping_uses_physical_then_virtual() {
        null_logger logger;
        sqf::fileio::impl_default fileio(logger);
        const auto root = std::filesystem::temp_directory_path()
                          / ("sqfvm-prefix-test-"
                             + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        const auto addon = root / "addon";
        const auto script = addon / "script.sqf";
        std::filesystem::create_directories(addon);
        {
            std::ofstream(addon / "$PBOPREFIX$", std::ios::binary) << "x/test";
            std::ofstream(script, std::ios::binary) << "true";
        }

        fileio.add_mapping_auto(root.string());
        const auto resolved = fileio.get_info("/x/test/script.sqf", {});
        std::error_code error;
        const bool success = resolved.has_value()
                             && std::filesystem::equivalent(resolved->physical, script, error) && !error;
        std::filesystem::remove_all(root, error);
        return success;
    }
}

int main() {
    if (!breakpoint_halts()) {
        std::cerr << "runtime did not halt at a source breakpoint\n";
        return 1;
    }
    if (!pause_is_observed()) {
        std::cerr << "runtime did not observe a cross-thread pause request\n";
        return 1;
    }
    if (!pathinfo_compares_all_fields()) {
        std::cerr << "runtime pathinfo equality ignored one or more fields\n";
        return 1;
    }
    if (!automatic_pbo_prefix_mapping_uses_physical_then_virtual()) {
        std::cerr << "runtime automatic $PBOPREFIX$ mapping used reversed paths\n";
        return 1;
    }
    return 0;
}
