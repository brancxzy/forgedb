/*
 * repl.c — interactive Read-Eval-Print Loop
 *
 * Provides the user-facing interface to ForgeDB.  Reads SQL statements
 * (possibly spanning multiple lines), parses and executes them, and
 * pretty-prints the results.
 *
 * Meta-commands (prefixed with \):
 *   \quit            — exit the REPL
 *   \help            — show available commands
 *   \tables          — list all tables
 *   \schema <table>  — show a table's column definitions
 */

#include <unistd.h>
#include <ctype.h>
#include "repl.h"

#ifdef __has_include
  #if __has_include(<readline/readline.h>)
    #include <readline/readline.h>
    #include <readline/history.h>
    #define HAS_READLINE 1
  #else
    #define HAS_READLINE 0
  #endif
#else
  #define HAS_READLINE 0
#endif

/* ─── Initialization ────────────────────────────────────────────────────── */

void repl_init(repl_t *r, catalog_t *cat, txn_manager_t *tm) {
    r->ctx.catalog     = cat;
    r->ctx.txn_mgr     = tm;
    r->ctx.current_txn = 0;
    r->interactive     = isatty(fileno(stdin));
}

/* ─── Read a line (with optional readline support) ──────────────────────── */

static char *read_line(const char *prompt) {
#if HAS_READLINE
    char *line = readline(prompt);
    if (line && *line) add_history(line);
    return line;
#else
    if (prompt) fputs(prompt, stdout);
    fflush(stdout);

    static char buf[REPL_MAX_INPUT];
    if (!fgets(buf, sizeof(buf), stdin)) return NULL;

    /* Remove trailing newline */
    size_t len = strlen(buf);
    if (len > 0 && buf[len - 1] == '\n') buf[len - 1] = '\0';

    return strdup(buf);
#endif
}

/* ─── Meta-command handling ─────────────────────────────────────────────── */

static bool handle_meta_command(repl_t *r, const char *input) {
    if (strcmp(input, "\\quit") == 0 || strcmp(input, "\\q") == 0) {
        printf("Goodbye!\n");
        exit(0);
    }

    if (strcmp(input, "\\help") == 0 || strcmp(input, "\\h") == 0) {
        printf("ForgeDB Commands:\n");
        printf("  \\quit            Exit the REPL\n");
        printf("  \\help            Show this help message\n");
        printf("  \\tables          List all tables\n");
        printf("  \\schema <table>  Show table schema\n");
        printf("\n");
        printf("SQL Statements (terminated with ';'):\n");
        printf("  CREATE TABLE name (col type, ...)\n");
        printf("  DROP TABLE name\n");
        printf("  INSERT INTO name VALUES (...)\n");
        printf("  SELECT ... FROM name [WHERE ...] [ORDER BY ...] [LIMIT n]\n");
        printf("  UPDATE name SET col = val [WHERE ...]\n");
        printf("  DELETE FROM name [WHERE ...]\n");
        printf("  BEGIN / COMMIT / ROLLBACK\n");
        return true;
    }

    if (strcmp(input, "\\tables") == 0 || strcmp(input, "\\dt") == 0) {
        catalog_t *cat = r->ctx.catalog;
        bool found = false;
        for (int i = 0; i < cat->num_tables; i++) {
            if (cat->tables[i].in_use) {
                printf("  %s\n", cat->tables[i].name);
                found = true;
            }
        }
        if (!found) printf("  (no tables)\n");
        return true;
    }

    if (strncmp(input, "\\schema ", 8) == 0) {
        const char *tname = input + 8;
        while (*tname == ' ') tname++;
        table_schema_t *ts = catalog_find_table(r->ctx.catalog, tname);
        if (!ts) {
            printf("Table '%s' not found.\n", tname);
        } else {
            printf("Table: %s\n", ts->name);
            printf("  %-20s %-10s %s\n", "Column", "Type", "Constraints");
            printf("  %-20s %-10s %s\n", "------", "----", "-----------");
            for (int i = 0; i < ts->num_cols; i++) {
                char constraints[64] = "";
                if (ts->cols[i].is_primary_key)
                    strcat(constraints, "PRIMARY KEY ");
                else if (ts->cols[i].not_null)
                    strcat(constraints, "NOT NULL ");
                printf("  %-20s %-10s %s\n",
                       ts->cols[i].name,
                       type_name(ts->cols[i].type),
                       constraints);
            }
        }
        return true;
    }

    if (input[0] == '\\') {
        printf("Unknown command: %s (try \\help)\n", input);
        return true;
    }

    return false;  /* not a meta-command */
}

/* ─── Execute a SQL string ──────────────────────────────────────────────── */

void repl_exec_string(repl_t *r, const char *sql) {
    parser_t parser;
    parser_init(&parser, sql);

    while (!parser.had_error) {
        stmt_t *stmt = parser_parse(&parser);
        if (!stmt) {
            if (parser.had_error) {
                fprintf(stderr, "ERROR: %s\n", parser.error);
            }
            break;
        }

        result_set_t rs;
        db_result_t rc = executor_exec(&r->ctx, stmt, &rs);
        if (rc != DB_OK) {
            fprintf(stderr, "ERROR: %s\n", db_strerror(rc));
        } else {
            result_set_print(&rs);
        }
        result_set_free(&rs);
        stmt_free(stmt);
    }
}

/* ─── Main REPL loop ────────────────────────────────────────────────────── */

void repl_run(repl_t *r) {
    if (r->interactive) {
        printf("ForgeDB — a tiny relational database\n");
        printf("Type \\help for help, \\quit to exit.\n\n");
    }

    char input_buf[REPL_MAX_INPUT];
    input_buf[0] = '\0';

    for (;;) {
        const char *prompt = (input_buf[0] == '\0')
                                 ? REPL_PROMPT
                                 : REPL_CONT_PROMPT;

        char *line = read_line(r->interactive ? prompt : NULL);
        if (!line) {
            /* EOF */
            if (r->interactive) printf("\n");
            break;
        }

        /* Skip empty lines */
        if (line[0] == '\0') {
            free(line);
            continue;
        }

        /* Meta-command (only on fresh input) */
        if (input_buf[0] == '\0' && line[0] == '\\') {
            handle_meta_command(r, line);
            free(line);
            continue;
        }

        /* Accumulate input */
        size_t cur_len = strlen(input_buf);
        size_t line_len = strlen(line);
        if (cur_len + line_len + 2 < REPL_MAX_INPUT) {
            if (cur_len > 0) {
                input_buf[cur_len] = ' ';
                cur_len++;
            }
            memcpy(input_buf + cur_len, line, line_len + 1);
        }
        free(line);

        /* Check if we have a complete statement (ends with ';') */
        size_t total = strlen(input_buf);
        /* Trim trailing whitespace to find the semicolon */
        int end = (int)total - 1;
        while (end >= 0 && (input_buf[end] == ' ' || input_buf[end] == '\t' ||
               input_buf[end] == '\n' || input_buf[end] == '\r'))
            end--;

        if (end >= 0 && input_buf[end] == ';') {
            repl_exec_string(r, input_buf);
            input_buf[0] = '\0';
        }
        /* Also handle transaction keywords that don't need semicolons */
        else {
            char upper[32] = {0};
            for (int i = 0; i < 31 && input_buf[i]; i++)
                upper[i] = (char)toupper((unsigned char)input_buf[i]);
            if (strcmp(upper, "BEGIN") == 0 ||
                strcmp(upper, "COMMIT") == 0 ||
                strcmp(upper, "ROLLBACK") == 0) {
                repl_exec_string(r, input_buf);
                input_buf[0] = '\0';
            }
        }
    }
}
