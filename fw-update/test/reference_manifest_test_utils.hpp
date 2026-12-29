// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright OpenBMC Authors
#pragma once

#include "package_test_utils.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

/** Test builders for NVIDIA reference manifests. Length fields can be
 *  overridden to produce malformed input.
 */
namespace pldm::fw_update::reference_manifest_test
{

using package_test::putBytes;
using package_test::putLe;

/** @brief One Subcomponent Information version 1 record */
struct ManifestRecord
{
    uint16_t identifier = 0x0100;
    uint8_t index = 0;
    uint8_t capability = 1;
    uint8_t compatibilityVersion = 7;
    std::vector<uint8_t> digest{};
    std::optional<uint16_t> recordLengthField{};
    std::optional<uint16_t> digestSizeField{};

    std::vector<uint8_t> serialize() const
    {
        std::vector<uint8_t> out;
        putLe(out, recordLengthField.value_or(9 + digest.size()), 2);
        putLe(out, identifier, 2);
        out.push_back(index);
        out.push_back(capability);
        out.push_back(compatibilityVersion);
        putLe(out, digestSizeField.value_or(digest.size()), 2);
        putBytes(out, digest);
        return out;
    }
};

/** @brief SVH (IANA, NVIDIA) and the version 1 format header, no entries */
inline std::vector<uint8_t> manifestEnvelope()
{
    return {0x04, 0x04, 0x47, 0x16, 0x00, 0x00, 0x28, 0xD9, 0xDD,
            0xD2, 0x8D, 0x2C, 0x44, 0x2C, 0xB3, 0x2C, 0x0B, 0x4D,
            0x72, 0x2C, 0xD5, 0xBB, 0x01, 0x15, 0x00, 0x00, 0x00};
}

/** @brief One inline TLV */
inline std::vector<uint8_t> manifestTlv(
    uint16_t type, uint8_t typeVersion, const std::vector<uint8_t>& value,
    std::optional<uint32_t> dataLengthField = {})
{
    std::vector<uint8_t> out;
    putLe(out, type, 2);
    out.push_back(typeVersion);
    putLe(out, dataLengthField.value_or(value.size()), 4);
    putBytes(out, value);
    return out;
}

/** @brief Value of a Subcomponent Information version 1 TLV
 *
 *  A securityVersionNumber of nullopt is written as 0xFFFF, not supplied.
 */
inline std::vector<uint8_t> subcomponentInfoValue(
    uint16_t componentImageIndex, const std::vector<ManifestRecord>& records,
    std::optional<uint16_t> countField = {},
    std::optional<uint16_t> securityVersionNumber = {})
{
    std::vector<uint8_t> out;
    putLe(out, componentImageIndex, 2);
    putLe(out, securityVersionNumber.value_or(0xFFFF), 2);
    putLe(out, countField.value_or(records.size()), 2);
    for (const auto& record : records)
    {
        putBytes(out, record.serialize());
    }
    return out;
}

/** @brief A Subcomponent Information version 1 TLV */
inline std::vector<uint8_t> subcomponentInfoTlv(
    uint16_t componentImageIndex, const std::vector<ManifestRecord>& records,
    std::optional<uint16_t> securityVersionNumber = {})
{
    return manifestTlv(0x0001, 1,
                       subcomponentInfoValue(componentImageIndex, records, {},
                                             securityVersionNumber));
}

/** @brief A complete manifest with one Subcomponent Information TLV */
inline std::vector<uint8_t> manifestWith(
    uint16_t componentImageIndex, const std::vector<ManifestRecord>& records,
    std::optional<uint16_t> securityVersionNumber = {})
{
    auto out = manifestEnvelope();
    putBytes(out, subcomponentInfoTlv(componentImageIndex, records,
                                      securityVersionNumber));
    return out;
}

} // namespace pldm::fw_update::reference_manifest_test
