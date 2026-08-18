#include "../database/context.hpp"

#include <sqlite3.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <sstream>
#include <string>

namespace {
    using sqfvm::language_server::database::tables::t_file;
    using sqfvm::language_server::database::tables::t_variable;
    using namespace sqlite_orm;

    [[noreturn]] void fail(const std::string &message) {
        std::cerr << message << '\n';
        std::exit(1);
    }

    struct temporary_database {
        std::filesystem::path path = std::filesystem::temp_directory_path()
                                     / ("sqfvm-lsp-case-"
                                        + std::to_string(std::chrono::high_resolution_clock::now()
                                                                 .time_since_epoch()
                                                                 .count())
                                        + ".sqlite");

        ~temporary_database() {
            std::error_code ignored;
            std::filesystem::remove(path, ignored);
        }
    };

    int collect_text(void *context, int column_count, char **values, char **) {
        auto &output = *static_cast<std::string *>(context);
        for (int index = 0; index < column_count; ++index) {
            if (values[index] != nullptr)
                output.append(values[index]);
        }
        return 0;
    }

    void migrated_database_uses_the_nocase_index() {
        temporary_database database;
        {
            // Model the pre-migration table exactly, except for its old BINARY
            // variable-name collation. sqlite_orm cannot observe that difference
            // through table_xinfo, so the compatibility index/predicate matter.
            auto legacy = make_storage(
                    database.path.string(),
                    make_table(
                            t_file::table_name,
                            make_column("id_pk", &t_file::id_pk, primary_key().autoincrement()),
                            make_column("last_changed", &t_file::last_changed),
                            make_column("path", &t_file::path),
                            make_column("is_ignored", &t_file::is_ignored),
                            make_column("is_outdated", &t_file::is_outdated),
                            make_column("is_deleted", &t_file::is_deleted)),
                    make_table(
                            t_variable::table_name,
                            make_column("id_pk", &t_variable::id_pk, primary_key().autoincrement()),
                            make_column("variable_name", &t_variable::variable_name),
                            make_column("scope", &t_variable::scope),
                            make_column("opt_file_fk", &t_variable::opt_file_fk),
                            foreign_key(&t_variable::opt_file_fk).references(&t_file::id_pk)));
            legacy.sync_schema();
            legacy.insert(t_variable{
                    .variable_name = "tst_fnc_hello",
                    .scope = "missionNamespace",
            });
        }

        {
            auto storage = make_storage(
                    database.path.string(),
                    make_table(
                            t_file::table_name,
                            make_column("id_pk", &t_file::id_pk, primary_key().autoincrement()),
                            make_column("last_changed", &t_file::last_changed),
                            make_column("path", &t_file::path),
                            make_column("is_ignored", &t_file::is_ignored),
                            make_column("is_outdated", &t_file::is_outdated),
                            make_column("is_deleted", &t_file::is_deleted)),
                    make_table(
                            t_variable::table_name,
                            make_column("id_pk", &t_variable::id_pk, primary_key().autoincrement()),
                            make_column("variable_name", &t_variable::variable_name, collate_nocase()),
                            make_column("scope", &t_variable::scope),
                            make_column("opt_file_fk", &t_variable::opt_file_fk),
                            foreign_key(&t_variable::opt_file_fk).references(&t_file::id_pk)),
                    make_index(
                            "idx_tVariable_scope_name",
                            &t_variable::scope,
                            indexed_column(&t_variable::variable_name).collate("NOCASE")));
            storage.sync_schema(false);
            const auto variables = storage.get_all<t_variable>(
                    where(c(&t_variable::scope) == "missionNamespace"
                          and (c(&t_variable::variable_name)
                               == "TST_FNC_HELLO").collate_nocase()));
            if (variables.size() != 1 || variables.front().variable_name != "tst_fnc_hello")
                fail("NOCASE lookup did not preserve and find the legacy variable row");
        }

        sqlite3 *connection{};
        if (sqlite3_open(database.path.string().c_str(), &connection) != SQLITE_OK)
            fail("could not open migrated test database");
        std::string index_sql;
        std::string query_plan;
        char *error{};
        const auto index_result = sqlite3_exec(
                connection,
                "SELECT sql FROM sqlite_master WHERE type='index' "
                "AND name='idx_tVariable_scope_name'",
                collect_text,
                &index_sql,
                &error);
        if (index_result != SQLITE_OK) {
            const std::string message = error == nullptr ? "unknown SQLite error" : error;
            sqlite3_free(error);
            sqlite3_close(connection);
            fail("could not inspect NOCASE index: " + message);
        }
        const auto plan_result = sqlite3_exec(
                connection,
                "EXPLAIN QUERY PLAN SELECT id_pk FROM tVariable "
                "WHERE scope='missionNamespace' "
                "AND variable_name='TST_FNC_HELLO' COLLATE NOCASE",
                collect_text,
                &query_plan,
                &error);
        if (plan_result != SQLITE_OK) {
            const std::string message = error == nullptr ? "unknown SQLite error" : error;
            sqlite3_free(error);
            sqlite3_close(connection);
            fail("could not inspect NOCASE query plan: " + message);
        }
        sqlite3_close(connection);

        if (index_sql.find("COLLATE NOCASE") == std::string::npos)
            fail("scope/name index does not explicitly use NOCASE");
        if (query_plan.find("idx_tVariable_scope_name") == std::string::npos)
            fail("case-insensitive symbol lookup does not use the scope/name index");
    }

    void generation_upgrade_discards_split_case_history() {
        temporary_database database;
        {
            auto schema_probe = sqfvm::language_server::database::internal::create_storage(
                    database.path.string());
            std::ostringstream schema_plan;
            for (const auto &[name, result]: schema_probe.sync_schema_simulate(false))
                schema_plan << name << ": " << result << "; ";
            try {
                schema_probe.sync_schema(false);
            } catch (const std::exception &exception) {
                fail(std::string{"fresh schema synchronization failed ("}
                     + schema_plan.str() + "): " + exception.what());
            }
        }
        {
            // Start from a complete cache schema. The first migration pass may inspect
            // and clear every mapped table before schema synchronization, so a partial
            // hand-built legacy fixture would not model a database the server created.
            sqfvm::language_server::database::context legacy(database.path);
            legacy.migrate();
            if (!legacy.good())
                fail("could not create generation-upgrade fixture: " + legacy.error());
            legacy.storage().remove_all<
                    sqfvm::language_server::database::internal::t_db_generation>();
            legacy.storage().insert(sqfvm::language_server::database::internal::t_db_generation{
                    .generation = 11,
            });
            legacy.storage().insert(t_variable{
                    .variable_name = "SharedName",
                    .scope = "missionNamespace",
            });
            legacy.storage().insert(t_variable{
                    .variable_name = "sharedname",
                    .scope = "missionNamespace",
            });
        }

        sqfvm::language_server::database::context migrated(database.path);
        migrated.migrate();
        if (!migrated.good())
            fail("generation upgrade failed: " + migrated.error());
        if (!migrated.storage().get_all<t_variable>().empty())
            fail("generation upgrade preserved split case-sensitive symbol history");
        const auto generations = migrated.storage().get_all<
                sqfvm::language_server::database::internal::t_db_generation>();
        if (generations.size() != 1
            || generations.front().generation
               != sqfvm::language_server::database::internal::t_db_generation::expected_generation) {
            fail("generation upgrade did not install the current cache generation");
        }
    }
}

int main() {
    try {
        migrated_database_uses_the_nocase_index();
        generation_upgrade_discards_split_case_history();
        return 0;
    } catch (const std::exception &exception) {
        fail(std::string{"database case test threw: "} + exception.what());
    }
}
