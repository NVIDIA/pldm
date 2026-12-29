// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright OpenBMC Authors
#pragma once

#include "fw-update/package_parser.hpp"

#include <libpldm/edac.h>
#include <libpldm/firmware_update.h>

#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <vector>

/** Test builder for firmware packages of package header format revision 4
 *  (DSP0267 v1.3.0) that carry ReferenceManifestData. The manifest is opaque
 *  bytes here; the NVIDIA format builders are in
 *  reference_manifest_test_utils.hpp. Prefer a package built by the package
 *  creator tool, such as test_pkg_v4_reference_manifest, when no field has
 *  to be made invalid.
 *
 *  test_pkg_v4_reference_manifest is built with tools/fw-update:
 *
 *    pldm_fwup_pkg_creator.py test_pkg_v4_reference_manifest \
 *        metadata-example-1.3.0.json image0.bin image1.bin image2.bin \
 *        --reference_manifest reference-manifest-example.bin
 *
 *  with the tool's two example files and imageN.bin holding the text line
 *  "component image N". Record 1 selects the example manifest; records 0
 *  and 2 have none.
 */
namespace pldm::fw_update::package_test
{

inline std::vector<uint8_t> readFile(const char* path)
{
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file),
            std::istreambuf_iterator<char>()};
}

/** @brief Parse the header of a package and then the whole package */
inline std::unique_ptr<PackageParser> parsePackage(
    const std::vector<uint8_t>& pkg)
{
    auto parser = parsePkgHeader(pkg.data(), pkg.size());
    if (parser)
    {
        parser->parse(pkg, pkg.size());
    }
    return parser;
}

/** @brief The reference manifest of a firmware device ID record of the
 *         package; empty when the record has none */
inline const FirmwareDeviceReferenceManifest& manifestOf(
    const PackageParser& parser, size_t recordIndex)
{
    return std::get<FirmwareDeviceReferenceManifest>(
        parser.getFwDeviceIDRecords().at(recordIndex));
}

inline void putLe(std::vector<uint8_t>& out, uint64_t value, size_t bytes)
{
    for (size_t i = 0; i < bytes; i++)
    {
        out.push_back(static_cast<uint8_t>(value >> (8 * i)));
    }
}

inline void putBytes(std::vector<uint8_t>& out,
                     const std::vector<uint8_t>& bytes)
{
    out.insert(out.end(), bytes.begin(), bytes.end());
}

/** @brief One component image of a test package */
struct PackageComponent
{
    uint16_t classification = 10;
    uint16_t identifier = 100;
    std::string version = "CompV1";
    std::vector<uint8_t> image = std::vector<uint8_t>(16, 0x5A);
};

/** @brief One firmware device ID record of a test package, matched by a
 *         UUID descriptor */
struct PackageRecord
{
    std::vector<uint8_t> uuid{};
    /** @brief ApplicableComponents as a bitmap; at most 8 components */
    uint8_t applicable = 0x01;
    std::vector<uint8_t> referenceManifest{};
    std::vector<uint8_t> packageData{};
    /** @brief Bytes written after the descriptors that DescriptorCount does
     *         not account for */
    std::vector<uint8_t> extraDescriptorBytes{};
    /** @brief DescriptorCount to write instead of 1 */
    std::optional<uint8_t> descriptorCountField{};
    /** @brief Write RecordLength without ReferenceManifestData, a literal
     *         reading of the field list of DSP0267 v1.3.0 Table 4 that puts
     *         the manifest after the record */
    bool recordLengthExcludesManifest = false;
};

/** @brief Build a complete package with package header format revision 4
 *         (DSP0267 v1.3.0), valid header and payload checksums included
 */
inline std::vector<uint8_t> buildPackage(
    const std::vector<PackageRecord>& records,
    const std::vector<PackageComponent>& components)
{
    std::vector<uint8_t> pkg = PLDM_PACKAGE_HEADER_IDENTIFIER_V1_3;
    pkg.push_back(PLDM_PACKAGE_HEADER_FORMAT_REVISION_FR04H);
    const size_t headerSizeOffset = pkg.size();
    putLe(pkg, 0, 2);
    // PackageReleaseDateTime
    putBytes(pkg, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0D,
                   0x0C, 0xE7, 0x07});
    // ComponentBitmapBitLength, PackageVersionString (ASCII)
    putLe(pkg, 8, 2);
    pkg.push_back(1);
    pkg.push_back(2);
    putBytes(pkg, {'V', '1'});

    pkg.push_back(static_cast<uint8_t>(records.size()));
    for (const auto& record : records)
    {
        std::vector<uint8_t> body;
        body.push_back(record.descriptorCountField.value_or(1));
        putLe(body, 0, 4); // DeviceUpdateOptionFlags
        body.push_back(1); // ComponentImageSetVersionStringType
        body.push_back(4); // ComponentImageSetVersionStringLength
        putLe(body, record.packageData.size(), 2);
        putLe(body, record.referenceManifest.size(), 4);
        body.push_back(record.applicable);
        putBytes(body, {'F', 'D', 'V', '1'});
        putLe(body, PLDM_FWUP_UUID, 2);
        putLe(body, record.uuid.size(), 2);
        putBytes(body, record.uuid);
        putBytes(body, record.extraDescriptorBytes);
        putBytes(body, record.packageData);
        putBytes(body, record.referenceManifest);
        const size_t recordLength =
            body.size() + 2 -
            (record.recordLengthExcludesManifest
                 ? record.referenceManifest.size()
                 : 0);
        putLe(pkg, recordLength, 2);
        putBytes(pkg, body);
    }

    pkg.push_back(0); // DownstreamDeviceIDRecordCount

    putLe(pkg, components.size(), 2);
    std::vector<size_t> locationOffsets;
    for (const auto& component : components)
    {
        putLe(pkg, component.classification, 2);
        putLe(pkg, component.identifier, 2);
        putLe(pkg, 0xFFFFFFFF, 4); // ComponentComparisonStamp
        putLe(pkg, 0, 2);          // ComponentOptions
        putLe(pkg, 0, 2);          // RequestedComponentActivationMethod
        locationOffsets.push_back(pkg.size());
        putLe(pkg, 0, 4);
        putLe(pkg, component.image.size(), 4);
        pkg.push_back(1);
        pkg.push_back(static_cast<uint8_t>(component.version.size()));
        pkg.insert(pkg.end(), component.version.begin(),
                   component.version.end());
        putLe(pkg, 0, 4); // ComponentOpaqueDataLength
    }

    constexpr size_t checksumsSize = 8;
    const size_t headerSize = pkg.size() + checksumsSize;
    pkg[headerSizeOffset] = static_cast<uint8_t>(headerSize);
    pkg[headerSizeOffset + 1] = static_cast<uint8_t>(headerSize >> 8);

    std::vector<uint8_t> payload;
    for (size_t i = 0; i < components.size(); i++)
    {
        const size_t location = headerSize + payload.size();
        for (size_t byte = 0; byte < 4; byte++)
        {
            pkg[locationOffsets[i] + byte] =
                static_cast<uint8_t>(location >> (8 * byte));
        }
        putBytes(payload, components[i].image);
    }

    putLe(pkg, pldm_edac_crc32(pkg.data(), pkg.size()), 4);
    putLe(pkg, pldm_edac_crc32(payload.data(), payload.size()), 4);
    putBytes(pkg, payload);
    return pkg;
}

} // namespace pldm::fw_update::package_test
