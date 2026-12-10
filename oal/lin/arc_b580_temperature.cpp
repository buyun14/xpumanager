/*
 * Copyright (C) 2026 Intel Corporation
 * SPDX-License-Identifier: MIT
 */

#include "lin.h"
#include "bdf.h"
#include "utility/compat/format.h"

#include <charconv>
#include <filesystem>
#include <fstream>

namespace {

constexpr uint32_t B580_PCI_ID = 0xe20b;
// Battlemage PCODE registers and TEMP_MASK in the Linux xe driver.
constexpr uint32_t PACKAGE_TEMPERATURE = 0x138434;
constexpr uint32_t VRAM_TEMPERATURE = 0x1382c0;
constexpr uint32_t TEMPERATURE_MASK = 0xff;
constexpr double MAX_TEMPERATURE_C = 150.0;

std::string readToken(const std::filesystem::path &path)
{
	std::ifstream file(path);
	std::string token;
	file >> token;
	return token;
}

std::optional<double> readHwmonTemperature(const std::filesystem::path &devicePath, bool memory)
{
	// xe reserves temp2 for the GPU package and temp3 for VRAM.
	const std::string_view label = memory ? "vram" : "pkg";
	const char *labelFile = memory ? "temp3_label" : "temp2_label";
	const char *inputFile = memory ? "temp3_input" : "temp2_input";
	std::error_code ec;
	for (std::filesystem::directory_iterator it(devicePath / "hwmon", ec), end; !ec && it != end; it.increment(ec)) {
		const auto &sensorPath = it->path();
		if (readToken(sensorPath / "name") != "xe" || readToken(sensorPath / labelFile) != label) {
			continue;
		}
		const auto reading = readToken(sensorPath / inputFile);
		int milliCelsius = 0;
		const auto *endOfReading = reading.data() + reading.size();
		const auto parsed = std::from_chars(reading.data(), endOfReading, milliCelsius);
		const double celsius = milliCelsius / 1000.0;
		if (parsed.ec == std::errc{} && parsed.ptr == endOfReading && celsius > 0.0 && celsius < MAX_TEMPERATURE_C) {
			return celsius;
		}
	}
	return std::nullopt;
}

} // namespace

std::optional<double> parseArcB580TemperatureRegister(std::string_view output, uint32_t address)
{
	// intel_reg prints one line such as "(0x00138434): 0x0000002e", with leading whitespace.
	const auto start = output.find_first_not_of(" \t");
	if (start == std::string_view::npos) {
		return std::nullopt;
	}
	output.remove_prefix(start);
	constexpr std::string_view delimiter = "): 0x";
	const auto separator = output.find(delimiter);
	if (!output.starts_with("(0x") || separator == std::string_view::npos) {
		return std::nullopt;
	}

	uint32_t reportedAddress = 0;
	const auto *addressEnd = output.data() + separator;
	const auto parsedAddress = std::from_chars(output.data() + 3, addressEnd, reportedAddress, 16);
	if (parsedAddress.ec != std::errc{} || parsedAddress.ptr != addressEnd || reportedAddress != address) {
		return std::nullopt;
	}

	output.remove_prefix(separator + delimiter.size());
	const auto lastDigit = output.find_last_not_of(" \t\r\n");
	if (lastDigit == std::string_view::npos) {
		return std::nullopt;
	}
	output = output.substr(0, lastDigit + 1);
	uint32_t rawReading = 0;
	const auto *readingEnd = output.data() + output.size();
	const auto parsedReading = std::from_chars(output.data(), readingEnd, rawReading, 16);
	const double celsius = rawReading & TEMPERATURE_MASK;
	if (parsedReading.ec != std::errc{} || parsedReading.ptr != readingEnd || celsius <= 0.0 ||
		celsius >= MAX_TEMPERATURE_C) {
		return std::nullopt;
	}
	return celsius;
}

std::optional<double> readArcB580Temperature(const std::string &bdf, bool memory)
{
	if (!isValidBdf(bdf)) {
		return std::nullopt;
	}
	const auto devicePath = std::filesystem::path("/sys/bus/pci/devices") / bdf;
	std::ifstream pciIdFile(devicePath / "device");
	uint32_t pciId = 0;
	if (!(pciIdFile >> std::hex >> pciId) || pciId != B580_PCI_ID || readToken(devicePath / "vendor") != "0x8086") {
		return std::nullopt;
	}
	std::error_code ec;
	const auto driver = std::filesystem::read_symlink(devicePath / "driver", ec);
	if (ec || driver.filename() != "xe") {
		return std::nullopt;
	}
	if (const auto reading = readHwmonTemperature(devicePath, memory)) {
		return reading;
	}

	// On older kernels the registers are accessible through BAR0, but xe has no hwmon files for them.
	// Keep the MMIO read in a bounded child process so a failed access cannot terminate xpu-smi.
	if (readToken(devicePath / "power/runtime_status") != "active" ||
		access((devicePath / "resource0").c_str(), R_OK) != 0 || access("/usr/bin/intel_reg", X_OK) != 0 ||
		access("/usr/bin/timeout", X_OK) != 0) {
		return std::nullopt;
	}
	const uint32_t address = memory ? VRAM_TEMPERATURE : PACKAGE_TEMPERATURE;
	auto result = execCommand(xpum::compat::format(
		"/usr/bin/timeout --kill-after=0.1s 1s /usr/bin/intel_reg --pci-slot={} read 0x{:x}", bdf, address));
	if (result.exitStatus() != 0) {
		return std::nullopt;
	}
	return parseArcB580TemperatureRegister(result.output(), address);
}
