#include <xrpl/protocol/digest.h>

#include <openssl/ripemd.h>
#include <openssl/sha.h>

#include <cstddef>

namespace xrpl {

OpensslSha512Hasher::OpensslSha512Hasher() noexcept
{
    SHA512_Init(ctx_.as<SHA512_CTX>());
}

void
OpensslSha512Hasher::operator()(void const* data, std::size_t size) noexcept
{
    SHA512_Update(ctx_.as<SHA512_CTX>(), data, size);
}

OpensslSha512Hasher::
operator ResultType() noexcept
{
    ResultType digest;
    SHA512_Final(digest.data(), ctx_.as<SHA512_CTX>());
    return digest;
}

//------------------------------------------------------------------------------

OpensslSha256Hasher::OpensslSha256Hasher() noexcept
{
    SHA256_Init(ctx_.as<SHA256_CTX>());
}

void
OpensslSha256Hasher::operator()(void const* data, std::size_t size) noexcept
{
    SHA256_Update(ctx_.as<SHA256_CTX>(), data, size);
}

OpensslSha256Hasher::
operator ResultType() noexcept
{
    ResultType digest;
    SHA256_Final(digest.data(), ctx_.as<SHA256_CTX>());
    return digest;
}

//------------------------------------------------------------------------------

RipeshaHasher::
operator ResultType() noexcept
{
    auto const d0 = Sha256Hasher::ResultType(h_);

    RIPEMD160_CTX ctx;
    RIPEMD160_Init(&ctx);
    RIPEMD160_Update(&ctx, d0.data(), d0.size());

    ResultType digest;
    RIPEMD160_Final(digest.data(), &ctx);
    return digest;
}

}  // namespace xrpl
