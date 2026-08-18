#ifndef SQFVM_LANGUAGE_SERVER_LSP_DATA_FILE_EVENTS_HPP
#define SQFVM_LANGUAGE_SERVER_LSP_DATA_FILE_EVENTS_HPP

#include "../lspserver.hpp"

#include <nlohmann/json.hpp>
#include <stdexcept>
#include <vector>

namespace lsp::data {
    enum class file_change_type : int {
        Created = 1,
        Changed = 2,
        Deleted = 3,
    };

    struct file_event {
        uri uri;
        file_change_type type;

        static file_event from_json(const nlohmann::json &node) {
            if (!node.contains("uri") || !node["uri"].is_string())
                throw std::invalid_argument("FileEvent.uri must be a string");
            if (!node.contains("type") || !node["type"].is_number_integer())
                throw std::invalid_argument("FileEvent.type must be an integer");

            const auto type_value = node["type"].get<int>();
            if (type_value < static_cast<int>(file_change_type::Created)
                || type_value > static_cast<int>(file_change_type::Deleted))
                throw std::invalid_argument("FileEvent.type is outside the LSP range 1..3");

            return {
                    .uri = lsp::data::uri(node["uri"].get<std::string>()),
                    .type = static_cast<file_change_type>(type_value),
            };
        }
    };

    struct did_change_watched_files_params {
        std::vector<file_event> changes;

        static did_change_watched_files_params from_json(const nlohmann::json &node) {
            if (!node.contains("changes") || !node["changes"].is_array())
                throw std::invalid_argument("DidChangeWatchedFilesParams.changes must be an array");

            did_change_watched_files_params result;
            result.changes.reserve(node["changes"].size());
            for (const auto &change: node["changes"])
                result.changes.push_back(file_event::from_json(change));
            return result;
        }
    };
}

#endif // SQFVM_LANGUAGE_SERVER_LSP_DATA_FILE_EVENTS_HPP
