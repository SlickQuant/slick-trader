#pragma once

#include <slick/logger.hpp>
#include <slick-trader/core/broker_status.hpp>
#include <slick-trader/strategy/istrategy.hpp>

#ifdef _WIN32
    #define SLICK_TRADER_EXPORT __declspec(dllexport)
    #define SLICK_TRADER_IMPORT __declspec(dllimport)
#else
    #define SLICK_TRADER_EXPORT __attribute__((visibility("default")))
    #define SLICK_TRADER_IMPORT
#endif

// Macro for strategy plugin authors to export their strategy
// Usage in strategy .cpp:
//   SLICK_TRADER_EXPORT_STRATEGY(MyStrategy)
//
// get_strategy_api_version() is the STRATEGY_API_VERSION it was built against: StrategyLoader
// loads only its own.
//
// SLICK_TRADER_EXPORT_HOST_HOOKS() is the version and set_* part, for the Python module to reuse
// (inside extern "C").
//
// The set_* entry points exist because a plugin links slick-trader-core statically
// and therefore owns private copies of the host's singletons. StrategyLoader calls
// them before create_strategy() to redirect the plugin at the host's instances.
#define SLICK_TRADER_EXPORT_HOST_HOOKS() \
    SLICK_TRADER_EXPORT uint32_t get_strategy_api_version() { \
        return slick::trader::STRATEGY_API_VERSION; \
    } \
    SLICK_TRADER_EXPORT void set_logger_instance(slick::logger::Logger* logger) { \
        slick::logger::Logger::set_instance(logger); \
    } \
    SLICK_TRADER_EXPORT void set_broker_status_registry(slick::trader::BrokerStatusRegistry* registry) { \
        slick::trader::BrokerStatusRegistry::set_instance(registry); \
    }

#define SLICK_TRADER_EXPORT_STRATEGY(StrategyClass) \
    extern "C" { \
        SLICK_TRADER_EXPORT_HOST_HOOKS() \
        SLICK_TRADER_EXPORT slick::trader::IStrategy* create_strategy() { \
            return new StrategyClass(); \
        } \
        SLICK_TRADER_EXPORT void destroy_strategy(slick::trader::IStrategy* strategy) { \
            delete strategy; \
        } \
        SLICK_TRADER_EXPORT const char* get_strategy_name() { \
            static StrategyClass instance; \
            return instance.name(); \
        } \
        SLICK_TRADER_EXPORT const char* get_strategy_version() { \
            static StrategyClass instance; \
            return instance.version(); \
        } \
    }
