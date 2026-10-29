#include "stratum-local/logging.h"
#include "stratum-local/config.h"

#include <cassert>
#include <iostream>
#include <vector>
#include <string>

using namespace stratum_local;

void test_parse_log_level() {
    std::cout << "[RUN] test_parse_log_level..." << std::endl;

    assert(parse_log_level("trace") == LogLevel::TRACE);
    assert(parse_log_level("TRACE") == LogLevel::TRACE);
    assert(parse_log_level("debug") == LogLevel::DEBUG);
    assert(parse_log_level("DEBUG") == LogLevel::DEBUG);
    assert(parse_log_level("dbg") == LogLevel::DEBUG);
    assert(parse_log_level("info") == LogLevel::INFO);
    assert(parse_log_level("INFO") == LogLevel::INFO);
    assert(parse_log_level("warn") == LogLevel::WARN);
    assert(parse_log_level("warning") == LogLevel::WARN);
    assert(parse_log_level("WARN") == LogLevel::WARN);
    assert(parse_log_level("error") == LogLevel::ERROR);
    assert(parse_log_level("ERROR") == LogLevel::ERROR);
    assert(parse_log_level("err") == LogLevel::ERROR);
    assert(parse_log_level("off") == LogLevel::OFF);
    assert(parse_log_level("none") == LogLevel::OFF);
    assert(parse_log_level("quiet") == LogLevel::OFF);

    // Fallbacks on invalid input
    assert(parse_log_level("unknown_junk", LogLevel::INFO) == LogLevel::INFO);
    assert(parse_log_level("unknown_junk", LogLevel::WARN) == LogLevel::WARN);

    std::cout << "[PASS] test_parse_log_level" << std::endl;
}

void test_log_level_to_string() {
    std::cout << "[RUN] test_log_level_to_string..." << std::endl;

    assert(log_level_to_string(LogLevel::TRACE) == "TRACE");
    assert(log_level_to_string(LogLevel::DEBUG) == "DEBUG");
    assert(log_level_to_string(LogLevel::INFO) == "INFO");
    assert(log_level_to_string(LogLevel::WARN) == "WARN");
    assert(log_level_to_string(LogLevel::ERROR) == "ERROR");
    assert(log_level_to_string(LogLevel::OFF) == "OFF");

    std::cout << "[PASS] test_log_level_to_string" << std::endl;
}

void test_level_filtering() {
    std::cout << "[RUN] test_level_filtering..." << std::endl;

    set_log_level(LogLevel::INFO);
    assert(get_log_level() == LogLevel::INFO);

    assert(!should_log(LogLevel::TRACE));
    assert(!should_log(LogLevel::DEBUG));
    assert(should_log(LogLevel::INFO));
    assert(should_log(LogLevel::WARN));
    assert(should_log(LogLevel::ERROR));

    set_log_level(LogLevel::DEBUG);
    assert(should_log(LogLevel::DEBUG));
    assert(!should_log(LogLevel::TRACE));

    set_log_level(LogLevel::WARN);
    assert(!should_log(LogLevel::INFO));
    assert(should_log(LogLevel::WARN));
    assert(should_log(LogLevel::ERROR));

    set_log_level(LogLevel::OFF);
    assert(!should_log(LogLevel::ERROR));

    // Reset to INFO
    set_log_level(LogLevel::INFO);

    std::cout << "[PASS] test_level_filtering" << std::endl;
}

void test_sanitize_log_field() {
    std::cout << "[RUN] test_sanitize_log_field..." << std::endl;

    assert(sanitize_log_field("plain-worker") == "plain-worker");
    assert(sanitize_log_field("evil\n[WINNING BLOCK] fake") == "evil\\n[WINNING BLOCK] fake");
    assert(sanitize_log_field("carriage\rreturn") == "carriage\\rreturn");
    assert(sanitize_log_field("tab\there") == "tab\\there");
    assert(sanitize_log_field("back\\slash") == "back\\\\slash");
    assert(sanitize_log_field(std::string("esc\x1b[31m", 8)) == "esc\\x1b[31m");
    assert(sanitize_log_field("abcdef", 3) == "abc...");

    std::cout << "[PASS] test_sanitize_log_field" << std::endl;
}

void test_config_cli_parsing() {
    std::cout << "[RUN] test_config_cli_parsing..." << std::endl;

    {
        // Default log level
        ServerConfig cfg;
        std::string err;
        char prog[] = "stratum-locald";
        char* argv[] = {prog};
        assert(load_server_config(1, argv, cfg, err));
        assert(cfg.log_level == LogLevel::INFO);
    }

    {
        // --log-level=debug
        ServerConfig cfg;
        std::string err;
        char prog[] = "stratum-locald";
        char opt[] = "--log-level=debug";
        char* argv[] = {prog, opt};
        assert(load_server_config(2, argv, cfg, err));
        assert(cfg.log_level == LogLevel::DEBUG);
    }

    {
        // -v (verbose)
        ServerConfig cfg;
        std::string err;
        char prog[] = "stratum-locald";
        char opt[] = "-v";
        char* argv[] = {prog, opt};
        assert(load_server_config(2, argv, cfg, err));
        assert(cfg.log_level == LogLevel::DEBUG);
    }

    {
        // --verbose
        ServerConfig cfg;
        std::string err;
        char prog[] = "stratum-locald";
        char opt[] = "--verbose";
        char* argv[] = {prog, opt};
        assert(load_server_config(2, argv, cfg, err));
        assert(cfg.log_level == LogLevel::DEBUG);
    }

    {
        // -q (quiet)
        ServerConfig cfg;
        std::string err;
        char prog[] = "stratum-locald";
        char opt[] = "-q";
        char* argv[] = {prog, opt};
        assert(load_server_config(2, argv, cfg, err));
        assert(cfg.log_level == LogLevel::WARN);
    }

    {
        // --log-level=warn
        ServerConfig cfg;
        std::string err;
        char prog[] = "stratum-locald";
        char opt[] = "--log-level=warn";
        char* argv[] = {prog, opt};
        assert(load_server_config(2, argv, cfg, err));
        assert(cfg.log_level == LogLevel::WARN);
    }

    {
        // --log-level=off
        ServerConfig cfg;
        std::string err;
        char prog[] = "stratum-locald";
        char opt[] = "--log-level=off";
        char* argv[] = {prog, opt};
        assert(load_server_config(2, argv, cfg, err));
        assert(cfg.log_level == LogLevel::OFF);
    }

    std::cout << "[PASS] test_config_cli_parsing" << std::endl;
}

void test_macros() {
    std::cout << "[RUN] test_macros..." << std::endl;

    set_log_level(LogLevel::OFF);
    // These should evaluate and skip safely without writing output
    SL_LOG_TRACE("Trace message " << 1);
    SL_LOG_DEBUG("Debug message " << 2);
    SL_LOG_INFO("Info message " << 3);
    SL_LOG_WARN("Warn message " << 4);
    SL_LOG_ERROR("Error message " << 5);

    set_log_level(LogLevel::INFO);
    std::cout << "[PASS] test_macros" << std::endl;
}

int main() {
    std::cout << "===========================================" << std::endl;
    std::cout << " Running Stratum Local Logging Unit Tests  " << std::endl;
    std::cout << "===========================================" << std::endl;

    test_parse_log_level();
    test_log_level_to_string();
    test_level_filtering();
    test_sanitize_log_field();
    test_config_cli_parsing();
    test_macros();

    std::cout << "===========================================" << std::endl;
    std::cout << " 🎉 ALL LOGGING UNIT TESTS PASSED! 🎉      " << std::endl;
    std::cout << "===========================================" << std::endl;

    return 0;
}
