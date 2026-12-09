#include "config.h"

#include "test_udp_router.h"

#include <chrono>
#include <future>
#include <netinet/in.h>
#include <random>
#include <type_traits>

#include "helpers/test_main_thread.h"
#include "torrent/download_info.h"
#include "torrent/net/fd.h"
#include "torrent/net/socket_address.h"
#include "torrent/runtime/runtime.h"
#include "torrent/system/callbacks.h"
#include "torrent/system/poll.h"
#include "torrent/utils/scope.h"
#include "tracker/thread_tracker.h"
#include "tracker/tracker_list.h"
#include "tracker/udp_router.h"

CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(test_udp_router, "tracker");

using namespace torrent::tracker;

namespace {

class test_tracker_quick_shutdown : public TestFixtureWithMainThread {
  CPPUNIT_TEST_SUITE(test_tracker_quick_shutdown);
  CPPUNIT_TEST(test_before_tracker_thread);
  CPPUNIT_TEST_SUITE_END();

public:
  void test_before_tracker_thread() {
    torrent::runtime::quick_shutdown();

    CPPUNIT_ASSERT(torrent::runtime::is_shutting_down());
    CPPUNIT_ASSERT(torrent::runtime::is_quick_shutting_down());
  }
};

CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(test_tracker_quick_shutdown, "tracker");

// Mirrors the construction in udp_router.cc, which is not reachable from here.
UdpRouter::random_engine
make_random_engine() {
  std::random_device rd;
  std::seed_seq      seed{rd(), rd(), rd(), rd(), rd(), rd(), rd(), rd()};

  UdpRouter::random_engine engine;
  engine.seed(seed);

  return engine;
}

struct silent_tracker {
  silent_tracker() {
    torrent::utils::scope_exit close_on_failure([this] { torrent::fd_close_and_clear_if_open(fd); });

    auto bind_address = torrent::sa_make_inet_h(INADDR_LOOPBACK, 0);

    fd = torrent::fd_open_family(torrent::fd_flag_datagram, AF_INET);
    CPPUNIT_ASSERT(fd != -1);
    CPPUNIT_ASSERT(torrent::fd_bind(fd, bind_address.get()));
    address = torrent::fd_get_socket_name(fd);
    CPPUNIT_ASSERT(address != nullptr);
    close_on_failure.release();
  }

  ~silent_tracker() { torrent::fd_close(fd); }

  int                      fd{-1};
  torrent::c_sa_shared_ptr address;
};

class test_udp_tracker_shutdown : public TestFixtureWithMainNetTrackerThread {
  CPPUNIT_TEST_SUITE(test_udp_tracker_shutdown);
  CPPUNIT_TEST(test_quick_shutdown);
  CPPUNIT_TEST(test_close_with_resolving_disconnected);
  CPPUNIT_TEST_SUITE_END();

public:
  void test_quick_shutdown();
  void test_close_with_resolving_disconnected();
};

CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(test_udp_tracker_shutdown, "tracker");

class udp_tracker_list : public torrent::TrackerList {
public:
  explicit udp_tracker_list(torrent::DownloadInfo& info) {
    set_info(&info);
    set_key(1);
  }

  ~udp_tracker_list() { clear(); }
};

void
wait_for_tracker_callbacks() {
  auto barrier = std::make_shared<std::promise<void>>();
  auto ready   = barrier->get_future();

  torrent::tracker_thread::callback([barrier] { barrier->set_value(); });
  CPPUNIT_ASSERT(ready.wait_for(5s) == std::future_status::ready);
}

} // namespace

// Transaction ids are the only thing separating a tracker's own responses from
// responses forged for a different tracker, so one observed id must not give up
// the ids that follow it. That rules out any engine whose state is small enough
// to search.
void
test_udp_router::test_random_engine_state() {
  using base_type = std::remove_cvref_t<decltype(std::declval<UdpRouter::random_engine&>().base())>;

  CPPUNIT_ASSERT(base_type::state_size * base_type::word_size >= 256);
}

// Two routers in the same process must not issue the same sequence, which they
// would if the engine were seeded from a fixed or near-fixed value.
void
test_udp_router::test_random_engine_seeding() {
  auto first  = make_random_engine();
  auto second = make_random_engine();

  bool differs = false;

  for (int i = 0; i < 8; i++)
    differs = differs || first() != second();

  CPPUNIT_ASSERT(differs);
}

void
test_udp_tracker_shutdown::test_quick_shutdown() {
  silent_tracker        silent;
  torrent::DownloadInfo info;
  udp_tracker_list      trackers(info);
  int                   failures = 0;

  auto url          = "udp://" + torrent::sa_pretty_str(silent.address.get()) + "/announce";
  auto inet6_router = torrent::ThreadTracker::thread_tracker()->udp_inet6_router();

  info.slot_left()        = [] { return 0; };
  info.slot_completed()   = [] { return 0; };
  trackers.slot_failure() = [&failures](auto, const auto&) { ++failures; };
  CPPUNIT_ASSERT(trackers.insert_url(0, url));
  CPPUNIT_ASSERT(trackers.insert_url(1, url));

  trackers.send_event(trackers.at(0), TrackerState::EVENT_STARTED);
  torrent::runtime::shutdown();
  trackers.send_event(trackers.at(1), TrackerState::EVENT_STOPPED);
  wait_for_tracker_callbacks();

  CPPUNIT_ASSERT(trackers.at(0).is_requesting_not_dht_scrape_disownable());
  CPPUNIT_ASSERT(trackers.at(1).is_requesting_not_dht_scrape_disownable());
  CPPUNIT_ASSERT(trackers.at(1).state().latest_event() == TrackerState::EVENT_STOPPED);

  torrent::runtime::quick_shutdown();
  wait_for_tracker_callbacks();

  CPPUNIT_ASSERT(!trackers.has_active_not_dht_scrape_disownable());
  CPPUNIT_ASSERT(!inet6_router->is_open());
  m_main_thread->test_process_events_without_cached_time();
  CPPUNIT_ASSERT_EQUAL(0, failures);

  auto poll_start = std::chrono::steady_clock::now();
  torrent::this_thread::poll()->do_poll(3s);
  auto poll_time = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - poll_start);

  CPPUNIT_ASSERT_MESSAGE("main poll waited " + std::to_string(poll_time.count()) + " ms", poll_time < 2s);

  trackers.send_event(trackers.at(0), TrackerState::EVENT_STARTED);
  wait_for_tracker_callbacks();
  m_main_thread->test_process_events_without_cached_time();

  CPPUNIT_ASSERT(!trackers.has_active());
  CPPUNIT_ASSERT_EQUAL(0, failures);
}

void
test_udp_tracker_shutdown::test_close_with_resolving_disconnected() {
  UdpRouter router;
  UdpRouter::key_type id = 0;
  int failures = 0;

  router.open(AF_INET);
  torrent::utils::scope_exit close_router([&router] { router.close(); });
  router.connect("tracker.invalid", 6969, {
      [](auto, auto& buffer) { buffer.write_32(0); },
      [](auto, auto&) { return false; },
      [&failures](auto, int, int) { ++failures; },
      [&id](auto connected_id) { id = connected_id; },
      nullptr,
    });

  router.disconnect(id);

  CPPUNIT_ASSERT_NO_THROW(router.close_for_shutdown());
  CPPUNIT_ASSERT_EQUAL(0, failures);
}
