
#include <test/jtx/Account.h>
#include <test/jtx/Env.h>
#include <test/jtx/amount.h>
#include <test/jtx/pay.h>

#include <xrpl/basics/CountedObject.h>
#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/json/json_value.h>
#include <xrpl/protocol/jss.h>

#include <cstdint>
#include <thread>

namespace xrpl {

class GetCounts_test : public beast::unit_test::Suite
{
    void
    testGetCounts()
    {
        using namespace test::jtx;
        Env env(*this);

        // Object counts are flushed in batches (see CountedObject), so the
        // values lag and cannot be compared against a second reading of the
        // registry. What can be checked is that the threshold was applied
        // to every counter which was reported.
        auto const checkThreshold = [this](json::Value const& counts, std::uint32_t minCount) {
            for (auto const& c : gCountedObjects)
            {
                if (counts.isMember(c.name()))
                    BEAST_EXPECTS(counts[c.name()].asUInt() >= minCount, c.name());
            }
        };

        json::Value result;
        {
            using namespace std::chrono_literals;
            // Add a little delay so the App's "uptime" will have a value.
            std::this_thread::sleep_for(1s);
            // check counts with no transactions posted
            result = env.rpc("get_counts")[jss::result];
            BEAST_EXPECT(result[jss::status] == "success");
            checkThreshold(result, 10);
            BEAST_EXPECT(result.isMember(jss::uptime) && !result[jss::uptime].asString().empty());
            BEAST_EXPECT(result.isMember(jss::dbKBTotal) && result[jss::dbKBTotal].asInt() > 0);
        }

        // create some transactions
        env.close();
        Account const alice{"alice"};
        Account const bob{"bob"};
        env.fund(XRP(10000), alice, bob);
        env.trust(alice["USD"](1000), bob);
        for (auto i = 0; i < 20; ++i)
        {
            env(pay(alice, bob, alice["USD"](5)));
            env.close();
        }

        {
            // check counts, default params
            result = env.rpc("get_counts")[jss::result];
            BEAST_EXPECT(result[jss::status] == "success");
            checkThreshold(result, 10);
            BEAST_EXPECT(!result.isMember(jss::local_txs));
        }
        {
            // make request with min threshold 100 and verify
            // that only counters at or above the threshold are reported
            result = env.rpc("get_counts", "100")[jss::result];
            BEAST_EXPECT(result[jss::status] == "success");
            checkThreshold(result, 100);
        }
        {
            // a threshold of zero reports every counter, whatever its value
            result = env.rpc("get_counts", "0")[jss::result];
            BEAST_EXPECT(result[jss::status] == "success");

            for (auto const& c : gCountedObjects)
                BEAST_EXPECTS(result.isMember(c.name()), c.name());
        }
        {
            // the largest possible threshold reports none of them
            result = env.rpc("get_counts", "4294967295")[jss::result];
            BEAST_EXPECT(result[jss::status] == "success");

            for (auto const& c : gCountedObjects)
                BEAST_EXPECTS(!result.isMember(c.name()), c.name());
        }
        {
            // local_txs field will exist when there are open Txs
            env(pay(alice, bob, alice["USD"](5)));
            result = env.rpc("get_counts")[jss::result];
            // deliberately don't call close so we have open Tx
            BEAST_EXPECT(result.isMember(jss::local_txs) && result[jss::local_txs].asInt() > 0);
        }
    }

public:
    void
    run() override
    {
        testGetCounts();
    }
};

BEAST_DEFINE_TESTSUITE(GetCounts, rpc, xrpl);

}  // namespace xrpl
