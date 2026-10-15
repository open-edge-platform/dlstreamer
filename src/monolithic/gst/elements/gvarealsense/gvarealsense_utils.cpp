/*******************************************************************************
 * Copyright (C) 2025 Intel Corporation
 *
 * SPDX-License-Identifier: MIT
 ******************************************************************************/

/**
 * @file gvarealsense_utils.cpp
 * @brief Utility functions for RealSense device detection and information gathering.
 *
 * This file provides helper functions to check device availability, enumerate
 * RealSense devices and their sensors, and print device information for debugging.
 * It interacts with the librealsense2 library and system utilities to facilitate
 * RealSense device management in GStreamer elements.
 */

#include <gst/gst.h>

#include "gvarealsense.h"
#include "gvarealsense_utils.h"

#include <string>

#ifdef __linux__
#include <limits.h>
#include <stdlib.h>

/**
 * @brief Maps a sysfs or /dev path to the sysfs directory of the USB device that owns it.
 *
 * A RealSense camera exposes several V4L2 nodes (depth, IR, color, metadata) on different USB interfaces, e.g.
 * .../usb2/2-1/2-1:1.0/video4linux/video0 and .../usb2/2-1/2-1:1.3/video4linux/video4. Stripping the
 * video4linux and interface components ("2-1:1.x") yields .../usb2/2-1 for all of them, so any node of a camera
 * matches that camera's RS2_CAMERA_INFO_PHYSICAL_PORT.
 *
 * @return The USB device sysfs path, or an empty string if @p path cannot be resolved.
 */
static std::string usb_device_sysfs_path(const std::string &path) {
    char resolved[PATH_MAX];
    if (!realpath(path.c_str(), resolved))
        return "";

    std::string p(resolved);
    size_t pos = p.find("/video4linux/");
    if (pos != std::string::npos)
        p.erase(pos);

    pos = p.rfind('/');
    if (pos != std::string::npos && p.find(':', pos) != std::string::npos)
        p.erase(pos);

    return p;
}

/**
 * @brief Finds the connected device that owns the V4L2 node @p devNode (e.g. /dev/video0, /dev/v4l/by-id/...).
 *
 * @return The device serial number, or an empty string if no device matches.
 */
static std::string serial_from_device_node(const std::string &devNode, rs2::device_list &devices) {
    char resolvedNode[PATH_MAX];
    if (!realpath(devNode.c_str(), resolvedNode))
        return "";

    gchar *nodeName = g_path_get_basename(resolvedNode);
    std::string usbPath = usb_device_sysfs_path(std::string("/sys/class/video4linux/") + nodeName);
    g_free(nodeName);
    if (usbPath.empty())
        return "";

    for (auto &&dev : devices) {
        if (!dev.supports(RS2_CAMERA_INFO_PHYSICAL_PORT))
            continue;
        if (usb_device_sysfs_path(dev.get_info(RS2_CAMERA_INFO_PHYSICAL_PORT)) == usbPath)
            return dev.get_info(RS2_CAMERA_INFO_SERIAL_NUMBER);
    }
    return "";
}
#endif

/**
 * @brief Resolves the "camera" property value to the serial number of a connected RealSense device.
 *
 * Accepted values, tried in order:
 * - NULL or empty: the only connected device (fails if more than one is connected),
 * - an exact serial number,
 * - a substring of the device name, e.g. "D415" (fails if it matches more than one device),
 * - on Linux, a V4L2 device node such as /dev/video0.
 *
 * @param camera The camera selector.
 * @param error Set to a human-readable reason when resolution fails.
 * @return The device serial number, or an empty string on failure.
 */
std::string resolve_device_serial(const char *camera, std::string &error) {
    const std::string cam = camera ? camera : "";

    try {
        rs2::context ctx;
        rs2::device_list devices = ctx.query_devices();

        if (devices.size() == 0) {
            error = "No RealSense devices found.";
            return "";
        }

        if (cam.empty()) {
            if (devices.size() == 1)
                return devices[0].get_info(RS2_CAMERA_INFO_SERIAL_NUMBER);
            error = std::to_string(devices.size()) +
                    " RealSense devices are connected; set the camera property to a serial number to select one.";
            return "";
        }

        for (auto &&dev : devices) {
            if (cam == dev.get_info(RS2_CAMERA_INFO_SERIAL_NUMBER))
                return cam;
        }

        std::string nameMatch;
        size_t nameMatches = 0;
        for (auto &&dev : devices) {
            if (std::string(dev.get_info(RS2_CAMERA_INFO_NAME)).find(cam) != std::string::npos) {
                nameMatch = dev.get_info(RS2_CAMERA_INFO_SERIAL_NUMBER);
                nameMatches++;
            }
        }
        if (nameMatches == 1)
            return nameMatch;
        if (nameMatches > 1) {
            error = "Camera '" + cam + "' matches " + std::to_string(nameMatches) +
                    " connected devices; use a serial number instead.";
            return "";
        }

#ifdef __linux__
        if (g_str_has_prefix(camera, "/dev/")) {
            std::string serial = serial_from_device_node(cam, devices);
            if (!serial.empty())
                return serial;

            // Backends such as RSUSB report a physical port that is not a sysfs path, so the node cannot be
            // matched. Keep the previous behavior of opening the camera when it is the only one connected.
            if (devices.size() == 1 && g_file_test(camera, G_FILE_TEST_EXISTS)) {
                GST_WARNING("resolve_device_serial: Could not map %s to a RealSense device; using the only "
                            "connected camera. Use a serial number for explicit selection.",
                            camera);
                return devices[0].get_info(RS2_CAMERA_INFO_SERIAL_NUMBER);
            }
        }
#endif

        error = "No connected RealSense device matches camera '" + cam + "'.";
    } catch (const rs2::error &e) {
        error = std::string("Failed to query RealSense devices: ") + e.what();
    }
    return "";
}

/**
 * @brief Detects and gathers information about sensors in a given RealSense device.
 *
 * This function queries all sensors present in the provided RealSense device (rsDev),
 * extracts their names, and iterates through each sensor's supported stream profiles.
 * For each profile, it collects the profile name, format, resolution, and frame rate,
 * and stores this information in the provided rsDeviceInfo structure (device).
 * The function logs debug information for each detected sensor profile.
 *
 * @param rsDev Reference to the RealSense device to inspect.
 * @param device Reference to the rsDeviceInfo structure where sensor information will be stored.
 * @return TRUE if sensors are detected and information is gathered successfully, FALSE otherwise.
 */
gboolean detectSensorsInRSDevice(rs2::device &rsDev, rsDeviceInfo &device) {
    gboolean bRet = FALSE;

    if (!rsDev) {
        GST_ERROR("detectSensorsInRSDevice: rsDev is NULL\n");
        return bRet;
    }

    auto sensors = rsDev.query_sensors();
    for (auto &&sensor : sensors) {
        rsSensorsInfo sensorInfo;
        sensorInfo.name = sensor.get_info(RS2_CAMERA_INFO_NAME);
        sensorInfo.formats.clear();
        sensorInfo.resolutions.clear();
        sensorInfo.fps.clear();

        auto stream_profiles = sensor.get_stream_profiles();
        for (auto &&profile : stream_profiles) // rs2::stream_profile
        {
            rsProfilesInfo profileInfo;
            profileInfo.name = profile.stream_name();
            profileInfo.formats.push_back(rs2_format_to_string(profile.format()));
            profileInfo.resolutions.push_back(
                {profile.as<rs2::video_stream_profile>().width(), profile.as<rs2::video_stream_profile>().height()});
            profileInfo.fps.push_back(profile.fps());
            sensorInfo.profiles.push_back(profileInfo);

            GST_CAT_DEBUG(gst_real_sense_debug, "Sensor: %s, Profile: %s, Format: %s, Resolution: %dx%d, FPS: %d\n",
                          sensorInfo.name.c_str(), profileInfo.name.c_str(), profileInfo.formats.back().c_str(),
                          profileInfo.resolutions.back().first, profileInfo.resolutions.back().second,
                          profileInfo.fps.back());
        }

        device.sensors.push_back(sensorInfo);
    }

    bRet = true;
    return bRet;
} // detectSensorsInRSDevice

/**
 * @brief Detects all connected RealSense devices and gathers their information.
 *
 * This function queries the system for all connected RealSense devices using librealsense.
 * For each detected device, it retrieves various device properties such as serial number,
 * firmware versions, physical port, debug information, product details, and more. It then
 * calls detectSensorsInRSDevice() to gather information about the sensors and their profiles
 * for each device. Successfully detected devices with their sensor information are added to
 * the provided deviceList structure.
 *
 * @param deviceList Reference to a _rsDeviceList structure where detected device information will be stored.
 * @return TRUE if device detection was performed (regardless of whether devices were found), FALSE otherwise.
 */
gboolean detectRealSenseDevices(_rsDeviceList &deviceList) {
    gboolean bRet = FALSE;
    rs2::context ctx;
    rs2::device_list devices = ctx.query_devices();

    for (auto &&dev : devices) {
        rsDeviceInfo deviceInfo;
        deviceInfo.serial_number = dev.get_info(RS2_CAMERA_INFO_SERIAL_NUMBER);
        deviceInfo.firmware_version = dev.get_info(RS2_CAMERA_INFO_FIRMWARE_VERSION);
        deviceInfo.recommended_firmware_version = dev.get_info(RS2_CAMERA_INFO_RECOMMENDED_FIRMWARE_VERSION);
        deviceInfo.physical_port = dev.get_info(RS2_CAMERA_INFO_PHYSICAL_PORT);
        deviceInfo.debug_op_code = dev.get_info(RS2_CAMERA_INFO_DEBUG_OP_CODE);
        deviceInfo.advanced_mode = dev.get_info(RS2_CAMERA_INFO_ADVANCED_MODE);
        deviceInfo.product_id = dev.get_info(RS2_CAMERA_INFO_PRODUCT_ID);
        deviceInfo.camera_locked = dev.get_info(RS2_CAMERA_INFO_CAMERA_LOCKED);
        deviceInfo.usb_type_descriptor = dev.get_info(RS2_CAMERA_INFO_USB_TYPE_DESCRIPTOR);
        deviceInfo.product_line = dev.get_info(RS2_CAMERA_INFO_PRODUCT_LINE);
        deviceInfo.asic_serial_number = dev.get_info(RS2_CAMERA_INFO_ASIC_SERIAL_NUMBER);
        deviceInfo.firmware_update_id = dev.get_info(RS2_CAMERA_INFO_FIRMWARE_UPDATE_ID);
        // deviceInfo.ip_address = dev.get_info(RS2_CAMERA_INFO_IP_ADDRESS); // Uncomment if needed
        deviceInfo.dfu_device_path = dev.get_info(RS2_CAMERA_INFO_DFU_DEVICE_PATH);

        // Detect sensors in the device
        if (!detectSensorsInRSDevice(dev, deviceInfo)) {
            GST_ERROR("detectRealSenseDevices: Failed to detect sensors in device %s\n",
                      deviceInfo.serial_number.c_str());
            // Add the device info to the list

        } else {
            deviceList.devices.push_back(deviceInfo);
            g_print("detectRealSenseDevices: Successfully detected device %s with %zu sensors.\n",
                    deviceInfo.serial_number.c_str(), deviceInfo.sensors.size());
        } // if
    }

    bRet = true;
    return bRet;
} // detectRealSenseDevices

/**
 * @brief Dumps detailed information about all detected RealSense devices.
 *
 * This function prints to the standard output a formatted summary of each RealSense device
 * found in the provided device list. For each device, it displays properties such as serial number,
 * firmware versions, physical port, debug information, product details, and more. Additionally,
 * it iterates through all sensors and their supported profiles, printing out the profile name,
 * format, resolution, and frame rate for each.
 *
 * @param deviceList Reference to a _rsDeviceList structure containing the list of detected devices.
 *
 * Example output includes device metadata and sensor profile details for debugging or informational purposes.
 */
void dumpRealSenseDevices(_rsDeviceList &deviceList) {
    g_print("=================================================\n");
    g_print("====  Dumping RealSense Devices Information: ====\n");

    if (deviceList.devices.empty()) {
        g_print("No RealSense devices found.\n");
        return;
    }

    g_print("Detected RealSense devices:\n");
    for (const auto &device : deviceList.devices) {
        g_print("Serial Number: %s\n", device.serial_number.c_str());
        g_print("Firmware Version: %s\n", device.firmware_version.c_str());
        g_print("Recommended Firmware Version: %s\n", device.recommended_firmware_version.c_str());
        g_print("Physical Port: %s\n", device.physical_port.c_str());
        g_print("Debug Op Code: %s\n", device.debug_op_code.c_str());
        g_print("Advanced Mode: %s\n", device.advanced_mode.c_str());
        g_print("Product ID: %s\n", device.product_id.c_str());
        g_print("Camera Locked: %s\n", device.camera_locked.c_str());
        g_print("USB Type Descriptor: %s\n", device.usb_type_descriptor.c_str());
        g_print("Product Line: %s\n", device.product_line.c_str());
        g_print("ASIC Serial Number: %s\n", device.asic_serial_number.c_str());
        g_print("Firmware Update ID: %s\n", device.firmware_update_id.c_str());
        // g_print("IP Address: %s\n", device.ip_address.c_str()); // Uncomment if needed
        g_print("DFU Device Path: %s\n", device.dfu_device_path.c_str());

        for (const auto &sensor : device.sensors) {
            g_print("\tSensor Name: %s\n", sensor.name.c_str());
            for (const auto &profile : sensor.profiles) {
                for (size_t i = 0; i < profile.formats.size(); ++i) {
                    g_print("\t\tProfile Name: %s, Format: %s, Resolution: %dx%d, FPS: %d\n", profile.name.c_str(),
                            profile.formats[i].c_str(), profile.resolutions[i].first, profile.resolutions[i].second,
                            profile.fps[i]);
                }
            }
        }
        g_print("-------------------------------------------------\n");
    }
    g_print("Total devices found: %zu\n", deviceList.devices.size());
} // dumpRealSenseDevices

/**
 * @brief Builds a buffer containing point cloud data in PCD (Point Cloud Library) format for x, y, z, r, g, b
 * variables.
 *
 * This function constructs a PCD file buffer (ASCII format) from provided vectors of x, y, z coordinates and r, g, b
 * color values. The output buffer can be saved directly as a .pcd file or used for further processing.
 *
 * @param x Vector of x coordinates.
 * @param y Vector of y coordinates.
 * @param z Vector of z coordinates.
 * @param r Vector of red color values (0-255).
 * @param g Vector of green color values (0-255).
 * @param b Vector of blue color values (0-255).
 * @return std::string containing the PCD file content.
 */
std::string build_pcd_buffer(const std::vector<float> &x, const std::vector<float> &y, const std::vector<float> &z,
                             const std::vector<uint8_t> &r, const std::vector<uint8_t> &g,
                             const std::vector<uint8_t> &b) {
    size_t num_points = x.size();
    if (y.size() != num_points || z.size() != num_points || r.size() != num_points || g.size() != num_points ||
        b.size() != num_points) {
        g_print("build_pcd_buffer: Input vector sizes do not match\n");
        return "";
    }

    std::ostringstream oss;
    oss << "# .PCD v0.7 - Point Cloud Data file format\n";
    oss << "VERSION 0.7\n";
    oss << "FIELDS x y z r g b\n";
    oss << "SIZE 4 4 4 1 1 1\n";
    oss << "TYPE F F F U U U\n";
    oss << "COUNT 1 1 1 1 1 1\n";
    oss << "WIDTH " << num_points << "\n";
    oss << "HEIGHT 1\n";
    oss << "VIEWPOINT 0 0 0 1 0 0 0\n";
    oss << "POINTS " << num_points << "\n";
    oss << "DATA ascii\n";

    for (size_t i = 0; i < num_points; ++i) {
        oss << x[i] << " " << y[i] << " " << z[i] << " " << static_cast<int>(r[i]) << " " << static_cast<int>(g[i])
            << " " << static_cast<int>(b[i]) << "\n";
    }

    return oss.str();
}