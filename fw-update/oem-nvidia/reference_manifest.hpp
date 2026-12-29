// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright OpenBMC Authors
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

/* NVIDIA reference manifest, carried in the ReferenceManifestData of a
 * firmware device ID record. It starts with the vendor header (SVH) of
 * DSP0267 v1.3.0, which decodeReferenceManifestHeader() reads. The rest is
 * the NVIDIA binary format: a format header followed by type-length-value
 * entries, all little-endian. That is the layout the
 * pldm_fwup_pkg_creator.py package tool packs and fwpkg_unpack.py
 * --parse_ref decodes.
 *
 *   format header FormatIdentifier (16), FormatVersion (1),
 *                 HeaderLength (2), Reserved (2)
 *   entry         Type (2), TypeVersion (1), DataLength (4), value
 *
 * A Subcomponent Information entry (Type 0x0001, TypeVersion 1) has a
 * value header and SubcomponentCount records as its value:
 *
 *   value header  ComponentImageInformationIndex (2),
 *                 SecurityVersionNumber (2), SubcomponentCount (2)
 *   record        RecordLength (2), SubcomponentIdentifier (2),
 *                 SubcomponentIdentifierIndex (1), ISSUCapability (1),
 *                 ISSUCompatibilityVersion (1),
 *                 CompatibilityDigestSize (2), CompatibilityDigest
 *
 * The security version number belongs to the component image. A
 * subcomponent record carries none.
 */

namespace pldm::fw_update::reference_manifest
{

/** @brief NVIDIA IANA Private Enterprise Number, the SVH VendorID */
constexpr uint32_t nvidiaEnterpriseNumber = 5703;

/** @brief FormatIdentifier of the NVIDIA reference manifest,
 *         28d9ddd2-8d2c-442c-b32c-0b4d722cd5bb, in the byte order of the
 *         PLDM PackageHeaderIdentifier
 */
constexpr std::array<uint8_t, 16> formatIdentifier{
    0x28, 0xD9, 0xDD, 0xD2, 0x8D, 0x2C, 0x44, 0x2C,
    0xB3, 0x2C, 0x0B, 0x4D, 0x72, 0x2C, 0xD5, 0xBB};

/** @brief Result of parsing the ReferenceManifestData of a firmware device
 *         ID record */
enum class ParseResult
{
    /** @brief ReferenceManifestLength is 0 */
    Absent,
    /** @brief Not this format: the SVH is not IANA/NVIDIA or the format
     *         identifier differs */
    NotRecognized,
    /** @brief This format, but an envelope version, header length or
     *         reserved value other than the version 1 ones */
    Unsupported,
    /** @brief This format and version, but a length, count, bounds or
     *         uniqueness rule is violated */
    Malformed,
    /** @brief Structurally valid version 1 manifest */
    Valid,
};

/** @brief One candidate subcomponent of a package component image
 *         (Subcomponent Information version 1 record)
 */
struct SubcomponentRecord
{
    uint16_t identifier{};
    uint8_t index{};
    /** @brief ISSUCapability: 0 is false, 1 is true */
    bool issuCapable{};
    /** @brief ISSUCompatibilityVersion: compared for equality only */
    uint8_t issuCompatibilityVersion{};
    std::vector<uint8_t> digest{};
};

/** @brief Subcomponent Information of one package component image */
struct SubcomponentInfo
{
    /** @brief Zero-based index into the package's component image
     *         information entries */
    size_t componentImageIndex{};
    /** @brief SecurityVersionNumber of the component image; nullopt when
     *         the package supplies none (0xFFFF). Zero is a supplied
     *         number. It is kept and not compared */
    std::optional<uint16_t> securityVersionNumber{};
    std::vector<SubcomponentRecord> records{};
};

/** @brief A parsed ReferenceManifestData: the parse result and, when it is
 *         a valid manifest, the Subcomponent Information it carries
 *
 *  This is the NVIDIA format and is built with oem-nvidia only. DSP0267
 *  defines the vendor header and leaves the rest to the vendor, so there is
 *  no vendor-neutral manifest type. The second manifest format or the
 *  second consumer is the point to add a handler interface keyed on the
 *  SVHID and VendorID that decodeReferenceManifestHeader() returns.
 */
class Manifest
{
  public:
    /** @brief A manifest without entries
     *
     *  @param[in] parseResult - what the data is; Absent by default
     *  @param[in] detail - why it is not Valid, for logs
     */
    explicit Manifest(ParseResult parseResult = ParseResult::Absent,
                      std::string detail = {});

    /** @brief A structurally valid version 1 manifest
     *
     *  @param[in] subcomponentInfos - the Subcomponent Information TLVs of
     *             version 1, at most one per component image index
     */
    explicit Manifest(std::vector<SubcomponentInfo> subcomponentInfos);

    ParseResult getParseResult() const
    {
        return parseResult;
    }

    /** @brief Why the manifest is not Valid, for logs; empty when Valid */
    const std::string& getDetail() const
    {
        return detail;
    }

    /** @brief The Subcomponent Information of a package component image
     *
     *  A TLV of a Subcomponent Information version this parser does not
     *  know is skipped by its length, like a TLV of an unknown type, so its
     *  component has no entry here. A component without an entry cannot be
     *  evaluated.
     *
     *  @param[in] componentImageIndex - index into the package's component
     *             image information entries
     *
     *  @return the version 1 TLV for that index, else nullopt
     */
    std::optional<SubcomponentInfo> getSubcomponentInfo(
        size_t componentImageIndex) const;

  private:
    ParseResult parseResult;
    std::string detail;
    std::vector<SubcomponentInfo> subcomponentInfos;
};

/** @brief Parse the ReferenceManifestData of a firmware device ID record
 *
 *  parse() requires HeaderLength and Reserved to equal the version 1
 *  values. A longer header or a nonzero Reserved field is a format this
 *  parser does not know, so the manifest is Unsupported. An extension needs
 *  a new FormatVersion or a parser update.
 *
 *  @param[in] data - ReferenceManifestData
 *  @param[in] applicableComponents - component image indices of the
 *             enclosing record's ApplicableComponents; a Subcomponent
 *             Information TLV that references another index is malformed
 *
 *  @return the parse result and, when Valid, the decoded TLVs
 */
Manifest parse(std::span<const uint8_t> data,
               std::span<const size_t> applicableComponents);

} // namespace pldm::fw_update::reference_manifest
