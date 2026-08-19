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
    using sqfvm::language_server::database::tables::t_reference;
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
            std::filesystem::remove(path.string() + "-wal", ignored);
            std::filesystem::remove(path.string() + "-shm", ignored);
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

    void windows_file_paths_share_one_case_insensitive_row() {
#if defined(_WIN32)
        temporary_database database;
        sqfvm::language_server::database::context context(database.path);
        context.migrate();
        if (!context.good())
            fail("could not create file-path identity fixture: " + context.error());

        const auto created = context.db_get_file_from_path(
                "A:/Project/Includes/Definitions.inc", true);
        const auto found = context.db_get_file_from_path(
                "a:/project/includes/DEFINITIONS.INC", false);
        if (!created.has_value() || !found.has_value() || created->id_pk != found->id_pk)
            fail("case-varied Windows paths did not resolve to the same file row");

        std::string logged_error;
        auto [success, operation_found] =
                sqfvm::language_server::database::context::operations::find_file_by_path(
                        context,
                        [&](const std::string &message) { logged_error = message; },
                        "A:/PROJECT/INCLUDES/definitions.inc");
        if (!success || !operation_found.has_value() || operation_found->id_pk != created->id_pk)
            fail("operations::find_file_by_path missed a case-varied Windows path: " + logged_error);
        if (context.storage().count<t_file>() != 1)
            fail("case-varied Windows paths created duplicate file rows");
#endif
    }

    void cfg_function_completion_query_is_batched_and_indexed() {
        temporary_database database;
        sqfvm::language_server::database::context context(database.path);
        context.migrate();
        if (!context.good())
            fail("could not create completion-query fixture: " + context.error());

        auto &storage = context.storage();
        const auto mission_config = storage.insert(t_file{
                .is_deleted = false,
                .path = "A:/mission/description.ext",
        });
        const auto addon_config = storage.insert(t_file{
                .is_deleted = false,
                .path = "A:/addon/CONFIG.CPP",
        });
        const auto sqf_source = storage.insert(t_file{
                .is_deleted = false,
                .path = "A:/mission/init.sqf",
        });
        const auto deleted_config = storage.insert(t_file{
                .is_deleted = true,
                .path = "A:/old/config.cpp",
        });

        const auto alpha = storage.insert(t_variable{
                .variable_name = "TAG_fnc_alpha",
                .scope = "missionNamespace",
        });
        const auto beta = storage.insert(t_variable{
                .variable_name = "TAG_fnc_beta",
                .scope = "missionNamespace",
        });
        const auto ordinary_global = storage.insert(t_variable{
                .variable_name = "ordinaryGlobal",
                .scope = "missionNamespace",
        });
        const auto deleted_function = storage.insert(t_variable{
                .variable_name = "OLD_fnc_removed",
                .scope = "missionNamespace",
        });

        const auto insert_reference = [&](uint64_t source_file, uint64_t variable, bool declaration) {
            storage.insert(t_reference{
                    .file_fk = source_file,
                    .source_file_fk = source_file,
                    .variable_fk = variable,
                    .access = t_reference::access_flags::set,
                    .types = t_reference::type_flags::code,
                    .is_declaration = declaration,
            });
        };
        insert_reference(mission_config, alpha, true);
        insert_reference(addon_config, alpha, true); // duplicate declaration must collapse
        insert_reference(addon_config, beta, true);
        insert_reference(addon_config, ordinary_global, false);
        insert_reference(sqf_source, ordinary_global, true);
        insert_reference(deleted_config, deleted_function, true);

        std::string logged_error;
        const auto log = [&](const std::string &message) { logged_error = message; };
        auto [success, completion] =
                sqfvm::language_server::database::context::operations::
                        find_cfg_function_completion_variables(context, log, 10);
        if (!success)
            fail("batched completion query failed: " + logged_error);
        if (completion.is_incomplete
            || completion.variables.size() != 2
            || completion.variables[0].variable_name != "TAG_fnc_alpha"
            || completion.variables[1].variable_name != "TAG_fnc_beta") {
            fail("batched completion query returned non-CfgFunctions or duplicate rows");
        }

        auto [limited_success, limited] =
                sqfvm::language_server::database::context::operations::
                        find_cfg_function_completion_variables(context, log, 1);
        if (!limited_success || !limited.is_incomplete || limited.variables.size() != 1)
            fail("batched completion query did not report a truncated result");

        sqlite3 *connection{};
        if (sqlite3_open(database.path.string().c_str(), &connection) != SQLITE_OK)
            fail("could not open completion-query database");
        std::string query_plan;
        char *error{};
        const auto plan_result = sqlite3_exec(
                connection,
                "EXPLAIN QUERY PLAN "
                "SELECT v.id_pk, v.variable_name FROM tFile f "
                "JOIN tReference r ON r.source_file_fk=f.id_pk "
                "JOIN tVariable v ON v.id_pk=r.variable_fk "
                "WHERE f.is_deleted=0 AND (f.path LIKE '%.cpp' OR f.path LIKE '%.ext') "
                "AND r.is_declaration=1 AND r.access=2 AND r.types=1 "
                "GROUP BY v.id_pk ORDER BY v.variable_name LIMIT 11",
                collect_text,
                &query_plan,
                &error);
        if (plan_result != SQLITE_OK) {
            const std::string message = error == nullptr ? "unknown SQLite error" : error;
            sqlite3_free(error);
            sqlite3_close(connection);
            fail("could not inspect completion query plan: " + message);
        }
        sqlite3_close(connection);
        if (query_plan.find("idx_tReference_cfg_completion") == std::string::npos)
            fail("CfgFunctions completion query does not use its covering reference index: " + query_plan);
    }

    void migration_configures_concurrent_database_access() {
        temporary_database database;
        sqfvm::language_server::database::context context(database.path);
        context.migrate();
        if (!context.good())
            fail("could not migrate concurrent-access fixture: " + context.error());

        auto &storage = context.storage();
        if (storage.pragma.journal_mode() != sqlite_orm::journal_mode::WAL)
            fail("database migration did not enable WAL journal mode");

        // File-backed sqlite_orm storage opens connections on demand. Reading the
        // pragma here exercises a fresh connection and therefore the on_open hook.
        if (storage.pragma.busy_timeout()
            != sqfvm::language_server::database::context::busy_timeout_ms) {
            fail("new ORM connection did not inherit the SQLite busy timeout");
        }
    }
}

int main() {
    try {
        migrated_database_uses_the_nocase_index();
        generation_upgrade_discards_split_case_history();
        windows_file_paths_share_one_case_insensitive_row();
        cfg_function_completion_query_is_batched_and_indexed();
        migration_configures_concurrent_database_access();
        return 0;
    } catch (const std::exception &exception) {
        fail(std::string{"database case test threw: "} + exception.what());
    }
}
