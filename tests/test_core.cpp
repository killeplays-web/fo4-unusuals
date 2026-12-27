#include "../src/Core.h"
#include "../src/WorkQueue.h"
#include <bit>
#include <thread>
#include <limits>
#include <cstdio>
#include <sstream>

static int failures = 0;
#define CHECK(x) if (!(x)) { std::printf("FAIL line %d: %s\n", __LINE__, #x); ++failures; }

// Model the exact deadlock edge: a busy engine lock must be tried once,
// never unlocked on failure, and must not consume the queued work.
struct FakeInventoryLock
{
	bool busy = true;
	int readTries = 0, writeTries = 0, readUnlocks = 0, writeUnlocks = 0;
	bool try_lock_read() { ++readTries; return !busy; }
	bool try_lock_write() { ++writeTries; return !busy; }
	void unlock_read() { ++readUnlocks; }
	void unlock_write() { ++writeUnlocks; }
};

void TestWorkQueue()
{
	using Q = Core::WorkQueue;
	Q q;
	q.Enqueue(0);  // invalid ordinary reference
	q.Enqueue(42);
	q.Enqueue(42, Q::kWorld);
	q.Enqueue(42, Q::kRefresh, 7, 2);
	q.Enqueue(42, Q::kRefresh, 7, 3);
	q.Enqueue(99);
	CHECK(q.Take(10).empty());  // loading: collect, never process
	q.Resume();
	auto batch = q.Take(1);
	CHECK(batch.size() == 1);
	CHECK(batch[0].id == 42);
	CHECK((batch[0].flags & Q::kWorld) != 0);
	CHECK(batch[0].sales.at(7) == 5);
	CHECK(q.IsCurrent(batch[0].generation));

	FakeInventoryLock engine;
	{
		Core::TryInventoryLock<FakeInventoryLock, true> lock{ engine };
		CHECK(!lock);
	}
	CHECK(engine.writeTries == 1 && engine.writeUnlocks == 0);
	// An event arriving while the task is running is merged with the retry.
	q.Enqueue(42, Q::kRefresh, 7, 4);
	q.Retry(std::move(batch[0]));
	batch = q.Take(10);
	CHECK(batch.size() == 2);
	CHECK(batch[0].id == 99 && batch[1].id == 42);
	CHECK(batch[1].sales.at(7) == 9);
	CHECK((batch[1].flags & Q::kWorld) != 0);
	engine.busy = false;
	{
		Core::TryInventoryLock<FakeInventoryLock, true> lock{ engine };
		CHECK(static_cast<bool>(lock));
	}
	CHECK(engine.writeTries == 2 && engine.writeUnlocks == 1);
	{
		Core::TryInventoryLock<FakeInventoryLock, false> lock{ engine };
		CHECK(static_cast<bool>(lock));
	}
	engine.busy = true;
	{
		Core::TryInventoryLock<FakeInventoryLock, false> lock{ engine };
		CHECK(!lock);
	}
	CHECK(engine.readTries == 2 && engine.readUnlocks == 1);
	CHECK(q.Take(10).empty()); // processed, no repeated sale credit

	q.Enqueue(1);
	q.Enqueue(2);
	batch = q.Take(1);
	const auto oldGeneration = batch[0].generation;
	q.Reset(); // discard pending and invalidate in-flight work from old save
	CHECK(!q.IsCurrent(oldGeneration));
	q.Retry(std::move(batch[0]));
	q.EnqueueCurrent(oldGeneration, 2);
	q.Enqueue(3);
	CHECK(q.Take(10).empty());
	q.Resume();
	batch = q.Take(10);
	CHECK(batch.size() == 1 && batch[0].id == 3);
	CHECK(q.IsCurrent(batch[0].generation));

	q.Enqueue(0, Q::kScanActors);
	q.Enqueue(0, Q::kScanVendors);
	batch = q.Take(10);
	CHECK(batch.size() == 1 && batch[0].flags == (Q::kScanActors | Q::kScanVendors));
	const auto full = std::numeric_limits<std::uint32_t>::max();
	q.Enqueue(4, Q::kRefresh, 123, full);
	q.Enqueue(4, Q::kRefresh, 123, 10);
	batch = q.Take(1);
	CHECK(batch[0].sales.at(123) == full);

	// Concurrent engine producers: deduplication and exact sale counts,
	// with no F4SE task submission by any producer.
	std::vector<std::thread> producers;
	for (int i = 0; i < 4; ++i) {
		producers.emplace_back([&] {
			for (int n = 0; n < 1000; ++n) {
				q.Enqueue(100, Q::kRefresh, 8, 1);
				q.Enqueue(101, Q::kWorld);
			}
		});
	}
	for (auto& producer : producers) {
		producer.join();
	}
	batch = q.Take(10);
	CHECK(batch.size() == 2);
	CHECK(batch[0].id == 100 && batch[0].sales.at(8) == 4000);
	CHECK(batch[1].id == 101);
	CHECK(q.Take(10).empty());
}

void TestHats()
{
	const Core::Effect effect{ "fire", "Burning Flames", "", "HEAD", 1 };
	const std::vector<Core::Effect> effects{ effect, { "small", "Burning", "", "HEAD", 1 } };
	const auto name = Core::ApplyPrefix("Bowler Hat", &effect);
	CHECK(name == "* Burning Flames Bowler Hat");
	CHECK(Core::Match(effects, name) == &effects.front());
	CHECK(Core::Match(effects, "Burning Flames Bowler Hat") == &effects.front());
	CHECK(Core::Match(effects, "* Bowler Hat") == nullptr);
	CHECK(Core::Match(effects, "** Burning Flames Bowler Hat") == nullptr);

	// Exhaust every outcome through eight units including the all-winners
	// and no-winners cases. Model a single native split per successful draw.
	for (unsigned count = 1; count <= 8; ++count) {
		for (unsigned mask = 0; mask < (1u << count); ++mask) {
			unsigned budget = 32, draws = 0, remaining = count, equipped = 0;
			std::vector<std::string> winners;
			const auto result = Core::RollUnits(count, 0, budget, 0.5F,
				[&] { return (mask & (1u << draws++)) ? 0.25F : 0.75F; },
				[&](bool first) {
					CHECK(remaining > 0);
					CHECK(first == (draws == 1));
					--remaining;
					equipped += first ? 1u : 0u;
					winners.push_back(name);
					return true;
				});
			CHECK(draws == count && result.attempted == count && !result.writeFailed);
			CHECK(equipped == (mask & 1u));
			CHECK(result.won == winners.size() && result.won + remaining == count);
			CHECK(result.won == static_cast<unsigned>(std::popcount(mask)));
			const auto repeat = Core::RollUnits(remaining, remaining, budget, 1.0F,
				[] { return 0.0F; }, [](bool) { return true; });
			CHECK(repeat.attempted == 0);
		}
	}
	// A large stack resumes after its first slice with only misses outstanding.
	unsigned budget = 32, draws = 0;
	const auto coin = [&] { return (draws++ % 2) ? 0.1F : 0.9F; };
	const auto spare = [](bool first) { CHECK(!first); return true; };
	const auto first = Core::RollUnits(50, 0, budget, 0.5F, coin, spare);
	CHECK(!budget && first.won == 16);
	budget = 32;
	const auto second = Core::RollUnits(50 - first.won, first.attempted - first.won, budget, 0.5F, coin, spare);
	CHECK(second.won == 9 && draws == 50);
	const auto failed = Core::RollUnits(3, 0, budget, 1.0F, coin, [](bool) { return false; });
	CHECK(failed.writeFailed && failed.attempted == 1 && failed.won == 0);

	Core::Stock stock;
	const Core::StackKey a{ 100, 10, 1 }, b{ 100, 10, 2 };
	stock.plain[a] = 3;
	stock.ObserveRestock({ { 7, 11 } });
	auto restored = stock;
	restored.ObserveRestock({ { 7, 11 } });
	CHECK(restored.plain[a] == 3 && !restored.plain.contains(b));
	CHECK(Core::Consume(restored.plain[a], 1) == 1);
	CHECK(Core::Consume(restored.plain[a], 4) == 2);
	CHECK(Core::Consume(restored.plain[a], 4) == 0);
	stock.ObserveRestock({ { 7, 13 } });
	CHECK(stock.plain.empty());
}

void TestVisualRetry()
{
	using Q = Core::WorkQueue;
	using namespace std::chrono_literals;
	auto now = Q::Clock::time_point{};
	Q queue;
	queue.Resume();
	queue.Enqueue(77, Q::kRefresh | Q::kWorld, 125, 4);
	auto work = queue.Take(1, now).at(0);
	for (unsigned i = 1; i <= Q::kMaxVisualChecks; ++i) {
		CHECK(queue.CheckLater(work, now));
		CHECK(queue.Take(1, now + 99ms).empty());
		now += 1s;
		work = queue.Take(1, now).at(0);
		CHECK(work.id == 77 && work.flags == (Q::kVisual | Q::kWorld));
		CHECK(work.visualCheck == i && work.sales.empty());
	}
	CHECK(!queue.CheckLater(work, now));
	CHECK(queue.Take(1, now + 30s).empty());

	queue.Enqueue(88);
	work = queue.Take(1, now).at(0);
	CHECK(queue.CheckLater(work, now));
	queue.Enqueue(88); // changing hats cancels the old visual check
	auto fresh = queue.Take(1, now).at(0);
	CHECK(fresh.flags == Q::kRefresh && !fresh.visualCheck);
	CHECK(queue.Take(1, now + 1s).empty());
	CHECK(queue.CheckLater(fresh, now, true)); // missing initial inventory
	auto waiting = queue.Take(1, now + 1s).at(0);
	CHECK(waiting.flags == Q::kRefresh && waiting.visualCheck == 1);
	CHECK(queue.CheckLater(waiting, now));
	queue.Reset();
	queue.Resume();
	CHECK(queue.Take(1, now + 5s).empty());
}

int main()
{
	std::istringstream in("\xEF\xBB\xBF[effect]\r\n; note\r\n prefix = Burning Flames \r\nweight=2\r\nbad=x\r\n");
	const auto values = Core::Parse(in);
	CHECK(values.at("prefix") == "Burning Flames");
	CHECK(Core::Number(values, "weight", 1) == 2);
	CHECK(Core::Number(values, "bad", 7) == 7);

	const std::vector<Core::Effect> effects{
		{ "a", "Flames", "", "", 1 }, { "off", "Off", "", "", 0 }, { "b", "Burning Flames", "", "", 3 } };
	CHECK(Core::Pick(effects, 0.0F)->id == "a");
	CHECK(Core::Pick(effects, 0.3F)->id == "b");
	CHECK(Core::Pick(effects, 0.999F)->id == "b");
	CHECK(Core::Pick({}, 0.5F) == nullptr);
	CHECK(Core::Match(effects, "Burning Flames Bowler Hat")->id == "b");
	CHECK(Core::Match(effects, "Bowler Hat") == nullptr);
	CHECK(Core::Match(effects, "Flames") == nullptr);

	CHECK(Core::ValueBonus(0, 0.0F, 2500, 5000, 200) == 2500);
	CHECK(Core::ValueBonus(200, 1.0F, 2500, 5000, 200) == 5000);
	CHECK(Core::ValueBonus(9999, 9.0F, 2500, 5000, 200) == 5000);
	CHECK(Core::ValueBonus(100, 0.5F, 2500, 5000, 200) == 3750);

	TestWorkQueue();
	TestVisualRetry();
	TestHats();

	std::printf(failures ? "tests failed\n" : "all tests passed\n");
	return failures != 0;
}

