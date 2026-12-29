// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright OpenBMC Authors
#include "reference_manifest.hpp"

#include "fw-update/reference_manifest_header.hpp"

#include <algorithm>
#include <format>
#include <set>
#include <utility>

namespace pldm::fw_update::reference_manifest
{

namespace
{

/** @brief FormatVersion of the supported envelope */
constexpr uint8_t formatV1 = 1;

/** @brief HeaderLength of a version 1 format header: FormatIdentifier,
 *         FormatVersion, HeaderLength and Reserved, without the SVH and the
 *         entries */
constexpr size_t headerLengthV1 = 21;

/** @brief Size of an inline TLV header: Type, TypeVersion and DataLength */
constexpr size_t tlvHeaderSize = 7;

/** @brief TLV type that shall not appear */
constexpr uint16_t typeReserved = 0x0000;

/** @brief TLV type of Subcomponent Information */
constexpr uint16_t typeSubcomponentInformation = 0x0001;

/** @brief Supported TypeVersion of Subcomponent Information */
constexpr uint8_t subcomponentInformationV1 = 1;

/** @brief Offset of CompatibilityDigestSize in a version 1 subcomponent
 *         record, after RecordLength, the identifier, the index,
 *         ISSUCapability and ISSUCompatibilityVersion */
constexpr size_t subcomponentDigestSizeOffset = 7;

/** @brief Fixed bytes of a version 1 subcomponent record; RecordLength is
 *         exactly this plus the digest size */
constexpr size_t subcomponentRecordFixedSize =
    subcomponentDigestSizeOffset + sizeof(uint16_t);

/** @brief Offsets inside the format header, from FormatIdentifier */
constexpr size_t formatVersionOffset = formatIdentifier.size();
constexpr size_t headerLengthOffset = formatVersionOffset + 1;
constexpr size_t reservedOffset = headerLengthOffset + 2;

/** @brief Offsets inside the Subcomponent Information value header, after
 *         ComponentImageInformationIndex */
constexpr size_t securityVersionNumberOffset = 2;
constexpr size_t subcomponentCountOffset = 4;

/** @brief Size of the Subcomponent Information value header:
 *         ComponentImageInformationIndex, SecurityVersionNumber and
 *         SubcomponentCount */
constexpr size_t subcomponentInfoHeaderSize = 6;

/** @brief SecurityVersionNumber value that means the package supplies no
 *         number for the component image; zero is a supplied number */
constexpr uint16_t securityVersionNumberUnavailable = 0xFFFF;

/** @brief Little-endian readers; the callers have checked the bounds */
static uint16_t le16(std::span<const uint8_t> bytes, size_t offset)
{
    return static_cast<uint16_t>(
        bytes[offset] | (static_cast<uint16_t>(bytes[offset + 1]) << 8));
}

static uint32_t le32(std::span<const uint8_t> bytes, size_t offset)
{
    return static_cast<uint32_t>(bytes[offset]) |
           (static_cast<uint32_t>(bytes[offset + 1]) << 8) |
           (static_cast<uint32_t>(bytes[offset + 2]) << 16) |
           (static_cast<uint32_t>(bytes[offset + 3]) << 24);
}

/** @brief Decode the value of a Subcomponent Information version 1 TLV
 *
 *  @param[in] value - the TLV value, DataLength bytes
 *  @param[out] info - the decoded value
 *  @param[out] detail - what is wrong when false is returned
 *
 *  @return false when the value is malformed
 */
static bool parseSubcomponentInfo(std::span<const uint8_t> value,
                                  SubcomponentInfo& info, std::string& detail)
{
    if (value.size() < subcomponentInfoHeaderSize)
    {
        detail = std::format(
            "Subcomponent Information value of {} bytes is shorter than its header",
            value.size());
        return false;
    }
    info.componentImageIndex = le16(value, 0);
    if (const auto securityVersionNumber =
            le16(value, securityVersionNumberOffset);
        securityVersionNumber != securityVersionNumberUnavailable)
    {
        info.securityVersionNumber = securityVersionNumber;
    }
    const uint16_t count = le16(value, subcomponentCountOffset);
    auto rest = value.subspan(subcomponentInfoHeaderSize);

    std::set<std::pair<uint16_t, uint8_t>> keys;
    for (uint16_t recordIdx = 0; recordIdx < count; recordIdx++)
    {
        if (rest.size() < subcomponentRecordFixedSize)
        {
            detail = std::format(
                "subcomponent record {} of {} for component image {} is truncated",
                recordIdx, count, info.componentImageIndex);
            return false;
        }
        const size_t recordLength = le16(rest, 0);
        SubcomponentRecord record;
        record.identifier = le16(rest, 2);
        record.index = rest[4];
        const uint8_t capability = rest[5];
        record.issuCompatibilityVersion = rest[6];
        const size_t digestSize = le16(rest, subcomponentDigestSizeOffset);
        if (recordLength > rest.size())
        {
            detail = std::format(
                "subcomponent record {} for component image {} has RecordLength {} beyond the TLV value",
                recordIdx, info.componentImageIndex, recordLength);
            return false;
        }
        if (recordLength != subcomponentRecordFixedSize + digestSize)
        {
            detail = std::format(
                "subcomponent record {} for component image {} has RecordLength {}, expected {}",
                recordIdx, info.componentImageIndex, recordLength,
                subcomponentRecordFixedSize + digestSize);
            return false;
        }
        if (capability > 1)
        {
            detail = std::format(
                "subcomponent 0x{:04X} index {} for component image {} has reserved ISSUCapability {}",
                record.identifier, record.index, info.componentImageIndex,
                capability);
            return false;
        }
        record.issuCapable = capability == 1;
        if (!keys.emplace(record.identifier, record.index).second)
        {
            detail = std::format(
                "subcomponent 0x{:04X} index {} is repeated for component image {}",
                record.identifier, record.index, info.componentImageIndex);
            return false;
        }
        record.digest.assign(rest.begin() + subcomponentRecordFixedSize,
                             rest.begin() + recordLength);
        info.records.emplace_back(std::move(record));
        rest = rest.subspan(recordLength);
    }
    if (!rest.empty())
    {
        detail = std::format(
            "{} trailing bytes after the {} subcomponent records for component image {}",
            rest.size(), count, info.componentImageIndex);
        return false;
    }
    return true;
}

} // namespace

Manifest::Manifest(ParseResult parseResult, std::string detail) :
    parseResult(parseResult), detail(std::move(detail))
{}

Manifest::Manifest(std::vector<SubcomponentInfo> subcomponentInfos) :
    parseResult(ParseResult::Valid),
    subcomponentInfos(std::move(subcomponentInfos))
{}

std::optional<SubcomponentInfo> Manifest::getSubcomponentInfo(
    size_t componentImageIndex) const
{
    for (const auto& info : subcomponentInfos)
    {
        if (info.componentImageIndex == componentImageIndex)
        {
            return info;
        }
    }
    return std::nullopt;
}

Manifest parse(std::span<const uint8_t> data,
               std::span<const size_t> applicableComponents)
{
    if (data.empty())
    {
        return Manifest(ParseResult::Absent,
                        "the record has no reference manifest");
    }

    // A header that cannot be decoded, or of another registry or vendor,
    // is not this format
    const auto svh = decodeReferenceManifestHeader(data);
    if (!svh || svh->svhId != svhIdIana)
    {
        return Manifest(ParseResult::NotRecognized,
                        "the vendor header is not an IANA enterprise number");
    }
    // DSP0267 fixes VendorIDLen for the IANA registry: another length is a
    // broken header, not another vendor's format
    if (svh->vendorId.size() != svhIanaVendorIdLength)
    {
        return Manifest(
            ParseResult::Malformed,
            std::format("the IANA vendor header has VendorIDLen {}, not {}",
                        svh->vendorId.size(), svhIanaVendorIdLength));
    }
    if (le32(svh->vendorId, 0) != nvidiaEnterpriseNumber)
    {
        return Manifest(
            ParseResult::NotRecognized,
            "the vendor header is not the IANA enterprise number of NVIDIA");
    }
    auto header = svh->payload;
    if ((header.size() < formatIdentifier.size()) ||
        !std::equal(formatIdentifier.begin(), formatIdentifier.end(),
                    header.begin()))
    {
        return Manifest(
            ParseResult::NotRecognized,
            "the format identifier is not the reference manifest UUID");
    }

    // FormatVersion decides how the rest of the header is laid out, so it
    // is judged before the other fixed fields are read.
    if (header.size() <= formatVersionOffset)
    {
        return Manifest(ParseResult::Malformed,
                        "the format header ends before FormatVersion");
    }
    if (header[formatVersionOffset] != formatV1)
    {
        return Manifest(ParseResult::Unsupported,
                        std::format("FormatVersion {} is not supported",
                                    header[formatVersionOffset]));
    }
    if (header.size() < headerLengthV1)
    {
        return Manifest(ParseResult::Malformed,
                        std::format("the format header has {} of {} bytes",
                                    header.size(), headerLengthV1));
    }
    // Equality on purpose, not "at least": see parse() in the header. Keep
    // these checks strict.
    if (const auto headerLength = le16(header, headerLengthOffset);
        headerLength != headerLengthV1)
    {
        return Manifest(
            ParseResult::Unsupported,
            std::format("HeaderLength {} is not the version 1 value {}",
                        headerLength, headerLengthV1));
    }
    if (const auto reserved = le16(header, reservedOffset); reserved != 0)
    {
        return Manifest(
            ParseResult::Unsupported,
            std::format("the reserved header field is 0x{:04X}", reserved));
    }

    std::vector<SubcomponentInfo> subcomponentInfos;
    auto entries = header.subspan(headerLengthV1);
    while (!entries.empty())
    {
        const size_t entryOffset = data.size() - entries.size();
        if (entries.size() < tlvHeaderSize)
        {
            return Manifest(
                ParseResult::Malformed,
                std::format(
                    "{} trailing bytes at offset {} cannot hold a TLV header",
                    entries.size(), entryOffset));
        }
        const uint16_t type = le16(entries, 0);
        const uint8_t typeVersion = entries[2];
        const size_t dataLength = le32(entries, 3);
        if (dataLength > entries.size() - tlvHeaderSize)
        {
            return Manifest(
                ParseResult::Malformed,
                std::format(
                    "TLV type 0x{:04X} at offset {} has DataLength {} beyond the manifest",
                    type, entryOffset, dataLength));
        }
        const auto value = entries.subspan(tlvHeaderSize, dataLength);
        entries = entries.subspan(tlvHeaderSize + dataLength);

        if (type == typeReserved)
        {
            return Manifest(ParseResult::Malformed,
                            std::format("reserved TLV type 0x0000 at offset {}",
                                        entryOffset));
        }
        // Another type, or a Subcomponent Information version this parser
        // does not know: the value is opaque and is skipped by its length.
        // A component left without an entry cannot be evaluated.
        if (type != typeSubcomponentInformation ||
            typeVersion != subcomponentInformationV1)
        {
            continue;
        }

        SubcomponentInfo info;
        std::string detail;
        if (!parseSubcomponentInfo(value, info, detail))
        {
            return Manifest(ParseResult::Malformed, std::move(detail));
        }
        if (std::ranges::find(applicableComponents, info.componentImageIndex) ==
            applicableComponents.end())
        {
            return Manifest(
                ParseResult::Malformed,
                std::format(
                    "Subcomponent Information references component image {} outside the record's ApplicableComponents",
                    info.componentImageIndex));
        }
        if (std::ranges::any_of(subcomponentInfos,
                                [&info](const SubcomponentInfo& existing) {
                                    return existing.componentImageIndex ==
                                           info.componentImageIndex;
                                }))
        {
            return Manifest(
                ParseResult::Malformed,
                std::format(
                    "more than one Subcomponent Information TLV for component image {}",
                    info.componentImageIndex));
        }
        subcomponentInfos.emplace_back(std::move(info));
    }

    return Manifest(std::move(subcomponentInfos));
}

} // namespace pldm::fw_update::reference_manifest
