// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright OpenBMC Authors
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace pldm::fw_update
{

/** @brief SVHID of the IANA Private Enterprise Number registry */
constexpr uint8_t svhIdIana = 0x04;

/** @brief VendorIDLen of that registry: an enterprise number is four bytes */
constexpr size_t svhIanaVendorIdLength = sizeof(uint32_t);

/** @brief The vendor header (SVH) at the start of a ReferenceManifestData
 *         and the data that follows it (DSP0267 v1.3.0 Tables 10 and 11)
 *
 *  DSP0267 defines only this header: SVHID, VendorIDLen and VendorID. The
 *  format of what follows belongs to the vendor the header names. The
 *  spans point into the decoded bytes.
 */
struct ReferenceManifestHeader
{
    /** @brief SVHID: the registry the VendorID is from */
    uint8_t svhId{};
    /** @brief VendorID, VendorIDLen bytes as found */
    std::span<const uint8_t> vendorId{};
    /** @brief The bytes after the header, in the vendor's format */
    std::span<const uint8_t> payload{};
};

/** @brief Decode the vendor header of a ReferenceManifestData
 *
 *  Only the structure is decoded. Whether VendorIDLen is the length that
 *  the registry of SVHID requires is left to the caller that knows the
 *  registry.
 *
 *  @param[in] data - ReferenceManifestData
 *
 *  @return the header and the bytes after it; nullopt when the data ends
 *          inside the header
 */
inline std::optional<ReferenceManifestHeader> decodeReferenceManifestHeader(
    std::span<const uint8_t> data)
{
    // SVHID and VendorIDLen, one byte each, then the VendorID
    constexpr size_t fixedSize = 2;
    if (data.size() < fixedSize)
    {
        return std::nullopt;
    }
    const size_t vendorIdLength = data[1];
    if (data.size() - fixedSize < vendorIdLength)
    {
        return std::nullopt;
    }
    return ReferenceManifestHeader{
        .svhId = data[0],
        .vendorId = data.subspan(fixedSize, vendorIdLength),
        .payload = data.subspan(fixedSize + vendorIdLength)};
}

} // namespace pldm::fw_update
