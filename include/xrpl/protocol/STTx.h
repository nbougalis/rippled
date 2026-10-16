#pragma once

#include <xrpl/basics/CountedObject.h>
#include <xrpl/basics/Slice.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/json/json_value.h>
#include <xrpl/protocol/AccountID.h>
#include <xrpl/protocol/HashPrefix.h>
#include <xrpl/protocol/PublicKey.h>
#include <xrpl/protocol/Rules.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STBase.h>
#include <xrpl/protocol/STObject.h>
#include <xrpl/protocol/SecretKey.h>
#include <xrpl/protocol/SeqProxy.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/protocol/Sign.h>
#include <xrpl/protocol/TxFormats.h>

#include <boost/container/flat_set.hpp>

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace xrpl {

enum class TxnSql : char {
    New = 'N',
    Conflict = 'C',
    Held = 'H',
    Validated = 'V',
    Included = 'I',
    Unknown = 'U',
};

class STTx final : public STObject, public CountedObject<STTx>
{
    UInt256 tid_;
    TxType txType_;

public:
    static constexpr std::size_t kMinMultiSigners = 1;
    static constexpr std::size_t kMaxMultiSigners = 32;

    STTx() = delete;
    STTx(STTx const& other) = default;
    STTx&
    operator=(STTx const& other) = delete;

    explicit STTx(SerialIter& sit);
    explicit STTx(SerialIter&& sit);
    explicit STTx(STObject&& object);

    /**
     * Constructs a transaction.
     *
     * The returned transaction will have the specified type and
     * any fields that the callback function adds to the object
     * that's passed in.
     */
    STTx(TxType type, std::function<void(STObject&)> assembler);

    // STObject functions.
    [[nodiscard]] SerializedTypeID
    getSType() const noexcept override
    {
        return STI_TRANSACTION;
    }

    [[nodiscard]] std::string
    getFullText() const override;

    // Outer transaction functions / signature functions.

    /**
     * Returns the signature of this transaction.
     *
     * @return The signature, which is empty if there is none. It refers to
     *         storage owned by this object: see STObject::getFieldVL.
     */
    [[nodiscard]] Slice
    getSignature() const;

    [[nodiscard]] UInt256
    getSigningHash() const;

    [[nodiscard]] TxType
    getTxnType() const;

    /**
     * Returns the public key this transaction is signed with.
     *
     * @return The signing public key, which is empty for a multi-signed
     *         transaction. It refers to storage owned by this object: see
     *         STObject::getFieldVL.
     */
    [[nodiscard]] Slice
    getSigningPubKey() const;

    [[nodiscard]] SeqProxy
    getSeqProxy() const;

    [[nodiscard]] boost::container::flat_set<AccountID>
    getMentionedAccounts() const;

    [[nodiscard]] UInt256
    getTransactionID() const;

    [[nodiscard]] json::Value
    getJson(JsonOptions options) const override;

    [[nodiscard]] json::Value
    getJson(JsonOptions options, bool binary) const;

    /**
     * Sign the transaction as its account.
     *
     * @param publicKey The public key for signing.
     * @param secretKey The secret key for signing.
     */
    void
    sign(PublicKey const& publicKey, SecretKey const& secretKey);

    /**
     * Sign the transaction in one of its signature fields.
     *
     * The signature is bound to the role that made it, so it cannot be moved
     * into another role.
     *
     * @param publicKey The public key for signing.
     * @param secretKey The secret key for signing.
     * @param role The role signing the transaction.
     * @param rules The current ledger rules.
     */
    void
    sign(
        PublicKey const& publicKey,
        SecretKey const& secretKey,
        SignatureRole role,
        Rules const& rules);

    /**
     * Check the signature.
     *
     * @param rules The current ledger rules.
     * @return `true` if valid signature. If invalid, the error message string.
     */
    [[nodiscard]] std::expected<void, std::string>
    checkSign(Rules const& rules) const;

    [[nodiscard]] std::expected<void, std::string>
    checkBatchSign() const;

    // SQL Functions with metadata.
    static std::string const&
    getMetaSQLInsertReplaceHeader();

    [[nodiscard]] std::string
    getMetaSQL(std::uint32_t inLedger, std::string const& escapedMetaData) const;

    /**
     * The IDs of the inner transactions of a Batch.
     */
    [[nodiscard]] std::vector<UInt256>
    getBatchTransactionIDs() const;

    /**
     * The inner transactions of a Batch, built and validated at construction.
     * Always seated for Batch STTx instances (construction throws if oversized).
     */
    [[nodiscard]] std::vector<std::shared_ptr<STTx const>> const&
    getBatchTransactions() const;

    /**
     * The account responsible for the authorization: the delegate when
     * sfDelegate is present, otherwise the account.
     */
    [[nodiscard]] AccountID
    getInitiator() const;

    [[nodiscard]] AccountID
    getFeePayerID() const;

private:
    /**
     * Check the signature.
     *
     * @param rules The current ledger rules.
     * @param sigObject Reference to object that contains the signature fields.
     *     Will be *this more often than not.
     * @param role The role that made the signature in sigObject. Determines
     *     the signing prefix, which binds the signature to that role.
     * @return `true` if valid signature. If invalid, the error message string.
     */
    [[nodiscard]] std::expected<void, std::string>
    checkSign(Rules const& rules, STObject const& sigObject, SignatureRole role) const;

    [[nodiscard]] std::expected<void, std::string>
    checkSingleSign(STObject const& sigObject, HashPrefix prefix) const;

    [[nodiscard]] std::expected<void, std::string>
    checkMultiSign(STObject const& sigObject, HashPrefix prefix) const;

    [[nodiscard]] std::expected<void, std::string>
    checkBatchSingleSign(STObject const& batchSigner, std::vector<UInt256> const& txIds) const;

    [[nodiscard]] std::expected<void, std::string>
    checkBatchMultiSign(STObject const& batchSigner, std::vector<UInt256> const& txIds) const;

    void
    buildBatchTxns();

    [[nodiscard]] std::size_t
    copy(std::span<std::byte> buf) const override;
    [[nodiscard]] std::size_t
    move(std::span<std::byte> buf) override;

    friend class detail::STVar;
    std::optional<std::vector<std::shared_ptr<STTx const>>> batchTxns_;
};

/**
 * Whether every element of each array in an object, at any depth, is wrapped
 * in the element field its array declares.
 *
 * @param st The object to check.
 * @param reason Set to "<Array> element is <Field>." when the check fails.
 */
bool
isArrayElementOkay(STObject const& st, std::string& reason);

bool
passesLocalChecks(STTx const& tx, std::string&);

/**
 * Sterilize a transaction.
 *
 * The transaction is serialized and then deserialized,
 * ensuring that all equivalent transactions are in canonical
 * form. This also ensures that program metadata such as
 * the transaction's digest, are all computed.
 */
std::shared_ptr<STTx const>
sterilize(STTx const& stx);

/**
 * Check whether a transaction is a pseudo-transaction
 */
bool
isPseudoTx(STObject const& tx);

inline STTx::STTx(SerialIter&& sit)  // NOLINT(cppcoreguidelines-rvalue-reference-param-not-moved)
    : STTx(sit)
{
}

inline TxType
STTx::getTxnType() const
{
    return txType_;
}

inline Slice
STTx::getSigningPubKey() const
{
    return getFieldVL(sfSigningPubKey);
}

inline UInt256
STTx::getTransactionID() const
{
    return tid_;
}

}  // namespace xrpl
