#pragma once

#include <xrpl/json/json.h>

#include <boost/asio/buffer.hpp>
#include <boost/beast/core/multi_buffer.hpp>
#include <boost/container/static_vector.hpp>

#include <algorithm>
#include <cstddef>
#include <string_view>
#include <utility>

namespace xrpl::rpc {

/**
 * Serialize a JSON value to a boost::beast::multi_buffer.
 *
 * This lives here, and not in <xrpl/json/json.h>, so that the JSON library
 * does not depend on Boost.Beast: all it takes is json::stream and a sink.
 *
 * @param jv  The json::Value to serialize.
 * @param fmt The output format (compact by default).
 * @return    The serialized value.
 */
[[nodiscard]] inline boost::beast::multi_buffer
toMultiBuffer(json::Value const& jv, json::FormatOptions const& fmt = json::kCompactFormat)
{
    // json::stream sees only the sink interface, so every append is an
    // indirect call, and most of them carry only a few bytes. We gather
    // them into a chunk and hand whole chunks to the multi_buffer, which
    // keeps the number of prepare and commit cycles proportional to the
    // size of the output and not to the number of tokens in it.
    struct Sink final : json::StreamSink
    {
        boost::container::static_vector<char, 512> chunk;
        boost::beast::multi_buffer sb;

        void
        flush()
        {
            auto buf = sb.prepare(chunk.size());
            boost::asio::buffer_copy(buf, boost::asio::buffer(chunk.data(), chunk.size()));
            sb.commit(chunk.size());
            chunk.clear();
        }

        void
        append(std::string_view sv) override
        {
            while (!sv.empty())
            {
                std::size_t const n = std::min(sv.size(), chunk.capacity() - chunk.size());
                chunk.insert(chunk.end(), sv.begin(), sv.begin() + n);
                sv.remove_prefix(n);

                if (chunk.size() == chunk.capacity())
                    flush();
            }
        }
    };

    Sink sink;
    json::stream(jv, sink, fmt);

    if (!sink.chunk.empty())
        sink.flush();

    return std::move(sink.sb);
}

}  // namespace xrpl::rpc
