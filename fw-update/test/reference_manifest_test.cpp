// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright OpenBMC Authors
#include "fw-update/oem-nvidia/reference_manifest.hpp"
#include "fw-update/package_parser.hpp"
#include "reference_manifest_test_utils.hpp"

#include <algorithm>
#include <optional>
#include <string>
#include <vector>

#include <gtest/gtest.h>

using namespace pldm::fw_update;
using namespace pldm::fw_update::reference_manifest_test;

using reference_manifest::Manifest;
using reference_manifest::ParseResult;
using reference_manifest::SubcomponentInfo;
using reference_manifest::SubcomponentRecord;

namespace
{

/** @brief The worked binary example of the format:
 *         component image 2 with security version number 5, identifier
 *         0x0100 with candidate variants 2 and 3, 66 bytes */
const std::vector<uint8_t> workedExample{
    // SVH: IANA, NVIDIA PEN 5703
    0x04, 0x04, 0x47, 0x16, 0x00, 0x00,
    // Format UUID
    0x28, 0xD9, 0xDD, 0xD2, 0x8D, 0x2C, 0x44, 0x2C, 0xB3, 0x2C, 0x0B, 0x4D,
    0x72, 0x2C, 0xD5, 0xBB,
    // Envelope v1, header length 21, reserved zero
    0x01, 0x15, 0x00, 0x00, 0x00,
    // Type 1, version 1, data length 32
    0x01, 0x00, 0x01, 0x20, 0x00, 0x00, 0x00,
    // Component Image Information index 2, security version number 5,
    // record count 2
    0x02, 0x00, 0x05, 0x00, 0x02, 0x00,
    // Identifier 0x0100, index 2
    0x0D, 0x00, 0x00, 0x01, 0x02, 0x01, 0x07, 0x04, 0x00, 0x11, 0x22, 0x33,
    0x44,
    // Identifier 0x0100, index 3
    0x0D, 0x00, 0x00, 0x01, 0x03, 0x01, 0x07, 0x04, 0x00, 0xAA, 0xBB, 0xCC,
    0xDD};

/** @brief SecurityVersionNumber of the worked example */
constexpr uint16_t workedExampleSvn = 5;

/** @brief ApplicableComponents of the record of the worked example */
const std::vector<size_t> applicable{2};

static ManifestRecord variant2()
{
    return {
        .identifier = 0x0100, .index = 2, .digest = {0x11, 0x22, 0x33, 0x44}};
}

static ManifestRecord variant3()
{
    return {
        .identifier = 0x0100, .index = 3, .digest = {0xAA, 0xBB, 0xCC, 0xDD}};
}

static Manifest parseFor2(const std::vector<uint8_t>& data)
{
    return reference_manifest::parse(data, applicable);
}

/** @brief The worked example with one byte replaced */
static std::vector<uint8_t> patched(size_t offset, uint8_t value)
{
    auto data = workedExample;
    data[offset] = value;
    return data;
}

/** @brief The first bytes of the worked example */
static std::vector<uint8_t> truncated(size_t size)
{
    return {workedExample.begin(), workedExample.begin() + size};
}

static std::vector<uint8_t> joined(std::vector<uint8_t> data,
                                   const std::vector<uint8_t>& more)
{
    putBytes(data, more);
    return data;
}

/** @brief An empty envelope followed by one TLV */
static std::vector<uint8_t> envelopeWith(
    uint16_t type, uint8_t typeVersion, const std::vector<uint8_t>& value,
    std::optional<uint32_t> dataLengthField = {})
{
    return joined(manifestEnvelope(),
                  manifestTlv(type, typeVersion, value, dataLengthField));
}

struct Case
{
    const char* name;
    std::vector<uint8_t> data;
};

/** @brief Every case has the expected parse result, with a reason and without
 *         decoded entries */
static void expectParseResult(ParseResult expected,
                              const std::vector<Case>& cases)
{
    for (const auto& [name, data] : cases)
    {
        SCOPED_TRACE(name);
        const auto manifest = parseFor2(data);
        EXPECT_EQ(manifest.getParseResult(), expected);
        EXPECT_FALSE(manifest.getDetail().empty());
        for (const size_t componentImageIndex : {0, 1, 2, 5})
        {
            EXPECT_FALSE(
                manifest.getSubcomponentInfo(componentImageIndex).has_value());
        }
    }
}

static void expectMalformed(const std::vector<uint8_t>& data)
{
    expectParseResult(ParseResult::Malformed, {{"malformed", data}});
}

/** @brief Two records hold the same fields */
static void expectSameRecord(const SubcomponentRecord& actual,
                             const SubcomponentRecord& expected)
{
    EXPECT_EQ(actual.identifier, expected.identifier);
    EXPECT_EQ(actual.index, expected.index);
    EXPECT_EQ(actual.issuCapable, expected.issuCapable);
    EXPECT_EQ(actual.issuCompatibilityVersion,
              expected.issuCompatibilityVersion);
    EXPECT_EQ(actual.digest, expected.digest);
}

/** @brief Two lists hold the same records in the same order */
static void expectSameRecords(const std::vector<SubcomponentRecord>& actual,
                              const std::vector<SubcomponentRecord>& expected)
{
    ASSERT_EQ(actual.size(), expected.size());
    for (size_t i = 0; i < actual.size(); i++)
    {
        SCOPED_TRACE(i);
        expectSameRecord(actual[i], expected[i]);
    }
}

/** @brief Two Subcomponent Information entries hold the same fields */
static void expectSameInfo(const SubcomponentInfo& actual,
                           const SubcomponentInfo& expected)
{
    EXPECT_EQ(actual.componentImageIndex, expected.componentImageIndex);
    EXPECT_EQ(actual.securityVersionNumber, expected.securityVersionNumber);
    expectSameRecords(actual.records, expected.records);
}

} // namespace

TEST(ReferenceManifest, WorkedExampleByteForByte)
{
    ASSERT_EQ(workedExample.size(), 66U);
    // The builder used by the other cases reproduces the example exactly
    EXPECT_EQ(manifestWith(2, {variant2(), variant3()}, workedExampleSvn),
              workedExample);
    EXPECT_TRUE(std::equal(reference_manifest::formatIdentifier.begin(),
                           reference_manifest::formatIdentifier.end(),
                           workedExample.begin() + 6));
    EXPECT_EQ(reference_manifest::nvidiaEnterpriseNumber, 0x1647U);

    const auto manifest = parseFor2(workedExample);
    ASSERT_EQ(manifest.getParseResult(), ParseResult::Valid);
    EXPECT_TRUE(manifest.getDetail().empty());
    // A component image the manifest does not describe has no entry
    EXPECT_FALSE(manifest.getSubcomponentInfo(0).has_value());
    EXPECT_FALSE(manifest.getSubcomponentInfo(1).has_value());

    const auto forImage2 = manifest.getSubcomponentInfo(2);
    ASSERT_TRUE(forImage2.has_value());
    const auto& info = *forImage2;
    EXPECT_EQ(info.componentImageIndex, 2U);
    EXPECT_EQ(info.securityVersionNumber,
              std::optional<uint16_t>{workedExampleSvn});
    ASSERT_EQ(info.records.size(), 2U);
    expectSameRecord(info.records[0],
                     SubcomponentRecord{.identifier = 0x0100,
                                        .index = 2,
                                        .issuCapable = true,
                                        .issuCompatibilityVersion = 7,
                                        .digest = {0x11, 0x22, 0x33, 0x44}});
    expectSameRecord(info.records[1],
                     SubcomponentRecord{.identifier = 0x0100,
                                        .index = 3,
                                        .issuCapable = true,
                                        .issuCompatibilityVersion = 7,
                                        .digest = {0xAA, 0xBB, 0xCC, 0xDD}});
}

TEST(ReferenceManifest, AbsentWhenTheLengthIsZero)
{
    expectParseResult(ParseResult::Absent, {{"empty", {}}});
    EXPECT_FALSE(parseFor2({}).getSubcomponentInfo(2).has_value());
}

TEST(ReferenceManifest, NotRecognizedPayloads)
{
    const std::string json = R"({"subcomponents":[{"id":256,"index":3}]})";
    expectParseResult(ParseResult::NotRecognized,
                      {{"JSON payload", {json.begin(), json.end()}},
                       {"SVHID is not the IANA registry", patched(0, 0x01)},
                       {"another enterprise number", patched(2, 0x48)},
                       {"another format identifier", patched(6 + 15, 0x44)},
                       {"too short for the SVH", {0x04, 0x04, 0x47}},
                       {"SVH only", truncated(6)},
                       {"format identifier cut short", truncated(21)}});
}

TEST(ReferenceManifest, IanaVendorHeaderOfAnotherLengthIsMalformed)
{
    // DSP0267 fixes VendorIDLen for the IANA registry at 4: another length
    // is a broken header, not another vendor's format
    expectParseResult(ParseResult::Malformed,
                      {{"VendorIDLen is 2", patched(1, 0x02)},
                       {"VendorIDLen is 0", patched(1, 0x00)}});
    // A header that ends before its own VendorID cannot be decoded at all
    expectParseResult(ParseResult::NotRecognized,
                      {{"VendorIDLen beyond the data", patched(1, 0xFF)}});
}

TEST(ReferenceManifest, UnsupportedEnvelope)
{
    // A later version is not judged by the version 1 layout
    auto versionOnly = truncated(23);
    versionOnly[22] = 0x02;
    expectParseResult(ParseResult::Unsupported,
                      {{"FormatVersion 2", patched(22, 0x02)},
                       {"FormatVersion 2 and nothing after it", versionOnly},
                       {"HeaderLength 22", patched(23, 0x16)},
                       {"HeaderLength 0x0115", patched(24, 0x01)},
                       {"reserved low byte", patched(25, 0x01)},
                       {"reserved high byte", patched(26, 0x80)}});
}

TEST(ReferenceManifest, EmptyEnvelopeIsValidWithoutMetadata)
{
    const auto manifest = parseFor2(manifestEnvelope());
    EXPECT_EQ(manifest.getParseResult(), ParseResult::Valid);
    EXPECT_FALSE(manifest.getSubcomponentInfo(0).has_value());
    EXPECT_FALSE(manifest.getSubcomponentInfo(2).has_value());
}

TEST(ReferenceManifest, TlvWithZeroRecordsIsValid)
{
    // An empty candidate set, which is not the same as no metadata
    const auto manifest = parseFor2(manifestWith(2, {}));
    ASSERT_EQ(manifest.getParseResult(), ParseResult::Valid);
    ASSERT_TRUE(manifest.getSubcomponentInfo(2).has_value());
    EXPECT_TRUE(manifest.getSubcomponentInfo(2)->records.empty());
}

TEST(ReferenceManifest, MalformedFormatHeader)
{
    expectParseResult(ParseResult::Malformed,
                      {{"FormatVersion is missing", truncated(22)},
                       {"HeaderLength is missing", truncated(23)},
                       {"Reserved is cut short", truncated(26)}});
}

TEST(ReferenceManifest, MalformedTlvFraming)
{
    expectParseResult(
        ParseResult::Malformed,
        {{"one trailing byte", joined(workedExample, {0x00})},
         {"six bytes cannot hold a TLV header",
          joined(manifestEnvelope(), {0x01, 0x00, 0x01, 0x00, 0x00, 0x00})},
         {"DataLength one past the value",
          envelopeWith(0x0001, 1, subcomponentInfoValue(2, {}), 7)},
         {"last byte missing", truncated(65)},
         {"DataLength past the value of a skipped type",
          envelopeWith(0x0042, 1, {0x01, 0x02}, 3)},
         {"DataLength 0xFFFFFFFF", envelopeWith(0x0042, 1, {}, 0xFFFFFFFF)},
         {"DataLength past the value of an unsupported version",
          envelopeWith(0x0001, 2, {0x01}, 2)},
         {"reserved type 0x0000", envelopeWith(0x0000, 1, {})},
         {"reserved type 0x0000 after a valid TLV",
          joined(workedExample, manifestTlv(0x0000, 0, {0xDE, 0xAD}))}});
}

TEST(ReferenceManifest, MalformedSubcomponentInformationValue)
{
    auto cutByThree = subcomponentInfoValue(2, {variant2()});
    cutByThree.resize(cutByThree.size() - 3);
    auto cutInFixedPart = subcomponentInfoValue(2, {variant2()});
    cutInFixedPart.resize(6 + 7);
    expectParseResult(
        ParseResult::Malformed,
        {{"value shorter than its header",
          envelopeWith(0x0001, 1, {0x02, 0x00, 0x00})},
         {"value ends inside SubcomponentCount",
          envelopeWith(0x0001, 1, {0x02, 0x00, 0x05, 0x00, 0x00})},
         {"SubcomponentCount larger than the records present",
          envelopeWith(0x0001, 1,
                       subcomponentInfoValue(2, {variant2(), variant3()}, 3))},
         {"SubcomponentCount smaller than the records present",
          envelopeWith(0x0001, 1,
                       subcomponentInfoValue(2, {variant2(), variant3()}, 1))},
         {"record cut short in its digest",
          envelopeWith(0x0001, 1, cutByThree)},
         {"record cut short in its fixed part",
          envelopeWith(0x0001, 1, cutInFixedPart)}});
}

TEST(ReferenceManifest, MalformedRecordLength)
{
    // RecordLength must be exactly 9 + digest size, 13 for these records
    for (const uint16_t recordLength : {0, 8, 9, 12, 14, 0xFFFF})
    {
        SCOPED_TRACE(recordLength);
        auto record = variant3();
        record.recordLengthField = recordLength;
        expectMalformed(manifestWith(2, {variant2(), record}));
        expectMalformed(manifestWith(2, {record, variant2()}));
    }

    for (const uint16_t digestSize : {5, 3})
    {
        SCOPED_TRACE(digestSize);
        auto record = variant3();
        record.digestSizeField = digestSize;
        expectMalformed(manifestWith(2, {record}));
    }
}

TEST(ReferenceManifest, MalformedCapability)
{
    for (const uint8_t capability : {2, 3, 0x80, 0xFF})
    {
        SCOPED_TRACE(+capability);
        auto record = variant3();
        record.capability = capability;
        expectMalformed(manifestWith(2, {record}));
    }

    // 0 and 1 are the defined values
    auto record = variant3();
    record.capability = 0;
    const auto manifest = parseFor2(manifestWith(2, {record}));
    ASSERT_EQ(manifest.getParseResult(), ParseResult::Valid);
    EXPECT_FALSE(manifest.getSubcomponentInfo(2)->records[0].issuCapable);
}

TEST(ReferenceManifest, MalformedDuplicates)
{
    auto other = variant3();
    other.digest = {0x01, 0x02};
    other.capability = 0;
    expectParseResult(
        ParseResult::Malformed,
        {{"the same identifier and index twice",
          manifestWith(2, {variant3(), variant3()})},
         {"the same identifier and index with other fields",
          manifestWith(2, {variant2(), variant3(), other})},
         {"two TLVs for one component image",
          joined(manifestWith(2, {variant2()}),
                 subcomponentInfoTlv(2, {variant3()}))},
         {"two empty TLVs for one component image",
          joined(manifestWith(2, {}), subcomponentInfoTlv(2, {}))}});

    // The same index with another identifier is a different subcomponent
    auto otherIdentifier = variant3();
    otherIdentifier.identifier = 0x0101;
    EXPECT_EQ(
        parseFor2(manifestWith(2, {variant2(), variant3(), otherIdentifier}))
            .getParseResult(),
        ParseResult::Valid);
}

TEST(ReferenceManifest, MalformedComponentImageReference)
{
    // Component image 5 is not in the record's ApplicableComponents
    expectMalformed(manifestWith(5, {variant3()}));
    EXPECT_EQ(reference_manifest::parse(manifestWith(2, {variant3()}), {})
                  .getParseResult(),
              ParseResult::Malformed);

    // One TLV per applicable component image is fine
    const auto data = joined(manifestWith(0, {variant2()}),
                             subcomponentInfoTlv(2, {variant3()}));
    const std::vector<size_t> both{0, 2};
    const auto manifest = reference_manifest::parse(data, both);
    ASSERT_EQ(manifest.getParseResult(), ParseResult::Valid);
    ASSERT_TRUE(manifest.getSubcomponentInfo(0).has_value());
    ASSERT_TRUE(manifest.getSubcomponentInfo(2).has_value());
    EXPECT_EQ(manifest.getSubcomponentInfo(0)->records[0].index, 2);
    EXPECT_EQ(manifest.getSubcomponentInfo(2)->records[0].index, 3);
    EXPECT_FALSE(manifest.getSubcomponentInfo(1).has_value());
}

TEST(ReferenceManifest, UnknownTlvIsSkippedByDataLength)
{
    // Unknown types before, between and after: the values are opaque, even
    // when they look like a broken Subcomponent Information value
    auto data = envelopeWith(0x0002, 9, {0xFF, 0xFF, 0xFF});
    putBytes(data, subcomponentInfoTlv(2, {variant2(), variant3()},
                                       workedExampleSvn));
    putBytes(data, manifestTlv(0xFFFF, 1, {}));
    putBytes(data, manifestTlv(0x7001, 0, std::vector<uint8_t>(300, 0xA5)));

    const auto manifest = parseFor2(data);
    ASSERT_EQ(manifest.getParseResult(), ParseResult::Valid);
    const auto expected = parseFor2(workedExample).getSubcomponentInfo(2);
    ASSERT_TRUE(expected.has_value());
    ASSERT_TRUE(manifest.getSubcomponentInfo(2).has_value());
    expectSameInfo(*manifest.getSubcomponentInfo(2), *expected);
    EXPECT_FALSE(manifest.getSubcomponentInfo(0).has_value());

    // Only unknown types: valid, no metadata
    const auto none = parseFor2(envelopeWith(0x0002, 1, {0x01}));
    EXPECT_EQ(none.getParseResult(), ParseResult::Valid);
    EXPECT_FALSE(none.getSubcomponentInfo(2).has_value());
}

TEST(ReferenceManifest, UnknownSubcomponentInformationVersionIsSkipped)
{
    // An entry of a Subcomponent Information version the parser does not
    // know is opaque: it is skipped by its length, whatever its value
    // holds. The manifest stays valid and the component has no entry.
    auto manifest = parseFor2(envelopeWith(0x0001, 2, {0x02, 0x00, 0x63}));
    ASSERT_EQ(manifest.getParseResult(), ParseResult::Valid);
    EXPECT_FALSE(manifest.getSubcomponentInfo(0).has_value());
    EXPECT_FALSE(manifest.getSubcomponentInfo(2).has_value());

    // TypeVersion 0 is not version 1 either
    EXPECT_FALSE(
        parseFor2(envelopeWith(0x0001, 0, subcomponentInfoValue(2, {})))
            .getSubcomponentInfo(2)
            .has_value());

    // A version 1 entry beside one of another version is still read
    const auto data =
        joined(manifestWith(0, {variant3()}), manifestTlv(0x0001, 3, {0x01}));
    const std::vector<size_t> both{0, 1};
    manifest = reference_manifest::parse(data, both);
    ASSERT_EQ(manifest.getParseResult(), ParseResult::Valid);
    ASSERT_TRUE(manifest.getSubcomponentInfo(0).has_value());
    EXPECT_EQ(manifest.getSubcomponentInfo(0)->records.size(), 1U);
    EXPECT_FALSE(manifest.getSubcomponentInfo(1).has_value());
}

TEST(ReferenceManifest, SecurityVersionNumberIsPerComponentImage)
{
    // 0xFFFF means that the package supplies no number; zero is a supplied
    // number
    struct SvnCase
    {
        std::optional<uint16_t> written;
        std::optional<uint16_t> expected;
    };
    for (const auto& [written, expected] :
         {SvnCase{std::nullopt, std::nullopt}, SvnCase{0xFFFF, std::nullopt},
          SvnCase{0, 0}, SvnCase{5, 5}, SvnCase{0xFFFE, 0xFFFE}})
    {
        SCOPED_TRACE(written.value_or(0xFFFF));
        const auto manifest =
            parseFor2(manifestWith(2, {variant2(), variant3()}, written));
        ASSERT_EQ(manifest.getParseResult(), ParseResult::Valid);
        const auto info = manifest.getSubcomponentInfo(2);
        ASSERT_TRUE(info.has_value());
        EXPECT_EQ(info->securityVersionNumber, expected);
        // Only the number differs from the worked example
        expectSameRecords(
            info->records,
            parseFor2(workedExample).getSubcomponentInfo(2)->records);
    }

    // Each component image has its own number
    const auto data = joined(manifestWith(0, {variant2()}, 3),
                             subcomponentInfoTlv(2, {variant3()}));
    const std::vector<size_t> both{0, 2};
    const auto manifest = reference_manifest::parse(data, both);
    ASSERT_EQ(manifest.getParseResult(), ParseResult::Valid);
    EXPECT_EQ(manifest.getSubcomponentInfo(0)->securityVersionNumber,
              std::optional<uint16_t>{3});
    EXPECT_FALSE(
        manifest.getSubcomponentInfo(2)->securityVersionNumber.has_value());

    // A component image without subcomponent records still has its number
    const auto noRecords = parseFor2(manifestWith(2, {}, 9));
    ASSERT_EQ(noRecords.getParseResult(), ParseResult::Valid);
    EXPECT_EQ(noRecords.getSubcomponentInfo(2)->securityVersionNumber,
              std::optional<uint16_t>{9});
}

TEST(ReferenceManifest, DigestSizes)
{
    auto none = variant3();
    none.digest = {};
    auto sha384 = variant3();
    sha384.index = 4;
    sha384.digest = std::vector<uint8_t>(48, 0x3C);
    const auto manifest = parseFor2(manifestWith(2, {none, sha384}));
    ASSERT_EQ(manifest.getParseResult(), ParseResult::Valid);
    ASSERT_TRUE(manifest.getSubcomponentInfo(2).has_value());
    EXPECT_TRUE(manifest.getSubcomponentInfo(2)->records[0].digest.empty());
    EXPECT_EQ(manifest.getSubcomponentInfo(2)->records[1].digest,
              std::vector<uint8_t>(48, 0x3C));
}

TEST(ReferenceManifest, CreatorBuiltPackageManifestIsValid)
{
    // Record 1 of the package the package creator tool built (see
    // package_test_utils.hpp) carries the tool's example manifest: the
    // worked example, for component image 0. The parser and the tool agree
    // on every byte.
    const auto pkg = package_test::readFile("./test_pkg_v4_reference_manifest");
    const auto parser = package_test::parsePackage(pkg);
    ASSERT_NE(parser, nullptr);
    const auto& record = parser->getFwDeviceIDRecords().at(1);
    const auto& bytes = std::get<FirmwareDeviceReferenceManifest>(record);
    ASSERT_TRUE(bytes.has_value());
    EXPECT_EQ(*bytes, patched(34, 0x00));

    const auto manifest = reference_manifest::parse(
        *bytes, std::get<ApplicableComponents>(record));
    ASSERT_EQ(manifest.getParseResult(), ParseResult::Valid)
        << manifest.getDetail();
    EXPECT_FALSE(manifest.getSubcomponentInfo(1).has_value());
    EXPECT_FALSE(manifest.getSubcomponentInfo(2).has_value());
    const auto forImage0 = manifest.getSubcomponentInfo(0);
    ASSERT_TRUE(forImage0.has_value());
    const auto& info = *forImage0;
    EXPECT_EQ(info.componentImageIndex, 0U);
    EXPECT_EQ(info.securityVersionNumber,
              std::optional<uint16_t>{workedExampleSvn});
    expectSameRecords(info.records,
                      parseFor2(workedExample).getSubcomponentInfo(2)->records);

    // The component image index resolves through the package to the
    // component the creator wrote first
    const auto& image =
        parser->getComponentImageInfos().at(info.componentImageIndex);
    EXPECT_EQ(std::get<static_cast<size_t>(
                  ComponentImageInfoPos::CompClassificationPos)>(image),
              10);
    EXPECT_EQ(
        std::get<static_cast<size_t>(ComponentImageInfoPos::CompIdentifierPos)>(
            image),
        100);

    // Records without a manifest are Absent
    EXPECT_EQ(reference_manifest::parse(
                  package_test::manifestOf(*parser, 0)
                      .value_or(ReferenceManifestData{}),
                  std::get<ApplicableComponents>(
                      parser->getFwDeviceIDRecords().at(0)))
                  .getParseResult(),
              ParseResult::Absent);
}
