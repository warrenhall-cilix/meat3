// The WDB_LIVE switch and WDB_MODE=off (src/layer/live_logic.h, src/layer/mode.h).
#include <doctest/doctest.h>

#include <string>

#include "common/config.h"
#include "layer/live_logic.h"
#include "layer/mode.h"

using namespace wdb::live;

TEST_CASE("live: WDB_MODE=off parses and prints") {
    REQUIRE(wdb::parse_mode("off"));
    CHECK(*wdb::parse_mode("OFF") == wdb::Mode::Off);
    CHECK(std::string(wdb::to_string(wdb::Mode::Off)) == "off");
    CHECK(*wdb::parse_mode("") == wdb::Mode::Recon);
    CHECK(!wdb::parse_mode("of"));
}

TEST_CASE("live: WDB_LIVE values") {
    CHECK(parse_live("") == std::optional<bool>(true));
    CHECK(parse_live("on") == std::optional<bool>(true));
    CHECK(parse_live(" ON ") == std::optional<bool>(true));
    CHECK(parse_live("1") == std::optional<bool>(true));
    CHECK(parse_live("off") == std::optional<bool>(false));
    CHECK(parse_live("Off") == std::optional<bool>(false));
    CHECK(parse_live("0") == std::optional<bool>(false));
    CHECK(!parse_live("maybe"));
    CHECK(std::string(to_string(Live::On)) == "on");
    CHECK(std::string(to_string(Live::Off)) == "off");
    CHECK(std::string(to_string(Live::OffRestartNeeded)) == "off_restart_needed");
}

TEST_CASE("live: on -> off -> on -> off, and the one-time restart line") {
    LiveStep s = next_live(Live::On, true, false);
    CHECK(s.next == Live::On);
    CHECK(!s.log_off);
    CHECK(!s.log_restart);

    s = next_live(Live::On, false, false);
    CHECK(s.next == Live::Off);
    CHECK(s.log_off);
    CHECK(must_drop(s.next));

    s = next_live(Live::Off, false, false);  // rewritten, still off: no second line
    CHECK(s.next == Live::Off);
    CHECK(!s.log_off);

    s = next_live(Live::Off, true, false);  // back on: the running game cannot be re-armed
    CHECK(!turn_on_sound());
    CHECK(s.next == Live::OffRestartNeeded);
    CHECK(s.log_restart);
    CHECK(must_drop(s.next));

    s = next_live(Live::OffRestartNeeded, false, true);  // off again: plain off, no LIVE_OFF line (already off)
    CHECK(s.next == Live::Off);
    CHECK(!s.log_off);

    s = next_live(Live::Off, true, true);  // on again: restart needed, but the line was already written once
    CHECK(s.next == Live::OffRestartNeeded);
    CHECK(!s.log_restart);

    s = next_live(Live::OffRestartNeeded, true, true);  // unchanged
    CHECK(s.next == Live::OffRestartNeeded);
    CHECK(!s.log_restart);
}

TEST_CASE("live: an unparsable value changes nothing") {
    for (Live cur : {Live::On, Live::Off, Live::OffRestartNeeded}) {
        const LiveStep s = next_live(cur, std::nullopt, false);
        CHECK(s.next == cur);
        CHECK(!s.log_off);
        CHECK(!s.log_restart);
    }
    CHECK(!must_drop(Live::On));
}

TEST_CASE("live: file age") {
    CHECK(age_ms(1000000000ull, 1250000000ull) == 250);
    CHECK(age_ms(2000000000ull, 1000000000ull) == 0);
}

TEST_CASE("live: WDB_LIVE and WDB_MODE are known and a meat3-written file may set them") {
    const wdb::Config c = wdb::Config::build({}, "WDB_LIVE=off\nWDB_MODE=off\n");
    CHECK(c.get_string("WDB_LIVE") == "off");
    CHECK(c.warnings().empty());
    CHECK(wdb::unmapped_file_may_set("WDB_LIVE"));
    CHECK(wdb::unmapped_file_may_set("WDB_MODE"));
    const wdb::Config d = wdb::Config::build({"WDB_LIVE=on"}, "WDB_LIVE=off\n");
    CHECK(d.get_string("WDB_LIVE") == "on");  // the environment wins, as for every knob
    CHECK(wdb::Config::build({}, "").get_string("WDB_LIVE") == "on");
}

TEST_CASE("live: B is put to rest after a live_off turn-off only once nothing B owes is outstanding") {
    RestIn in;
    in.switch_off = true;
    in.afr_off_live = true;
    in.b_healthy = true;
    CHECK(b_rest_after_live_off(in) == RestWhy::Rest);
    RestIn t = in;
    t.switch_off = false;
    CHECK(b_rest_after_live_off(t) == RestWhy::SwitchOn);
    t = in;
    t.afr_off_live = false;  // AFR off for another reason (or still on): B keeps executing, as before
    CHECK(b_rest_after_live_off(t) == RestWhy::OtherReason);
    t = in;
    t.b_healthy = false;  // already degraded or lost: nothing to do, never a second degrade
    CHECK(b_rest_after_live_off(t) == RestWhy::NotHealthy);
    t = in;
    t.presents_queued = 1;  // a frame B rendered may still be queued for presentation
    CHECK(b_rest_after_live_off(t) == RestWhy::PresentsQueued);
    t = in;
    t.results_owed = 2;  // a readback / query record from B not yet delivered
    CHECK(b_rest_after_live_off(t) == RestWhy::ResultsOwed);
    t = in;
    t.queries_on_b = 1;  // a query whose result lives on B only
    CHECK(b_rest_after_live_off(t) == RestWhy::QueriesOnB);
    t.queries_on_b = -1;  // never below 0 in the layer; a negative sum must not hold B forever
    CHECK(b_rest_after_live_off(t) == RestWhy::Rest);
    t = in;
    t.copies_in_flight = 1;  // review F1: an overlapped copy (wait=gpu) whose copy-out or copy-in may still run on B
    CHECK(b_rest_after_live_off(t) == RestWhy::CopiesInFlight);
    CHECK(std::string(to_string(RestWhy::CopiesInFlight)) == "copies_in_flight");
    t = in;
    t.presents_queued = 3;
    t.results_owed = 1;
    t.queries_on_b = 4;
    CHECK(b_rest_after_live_off(t) == RestWhy::PresentsQueued);  // the first that holds it back, in order
    CHECK(std::string(to_string(RestWhy::QueriesOnB)) == "queries_on_b");
    CHECK(std::string(to_string(RestWhy::Rest)) == "rest");
}
