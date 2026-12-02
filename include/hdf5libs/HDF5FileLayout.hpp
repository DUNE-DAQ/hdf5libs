/**
 * @file HDF5FileLayout.hpp
 *
 * FileLayoutObject that is used to describe/provide instructions for
 * organizing DUNE DAQ HDF5 files.
 *
 * WK 02.02.2022 -- Future could make a FileLayout descriptor per SystemType
 *
 * This is part of the DUNE DAQ Application Framework, copyright 2020.
 * Licensing/copyright details are in the COPYING file that you should have
 * received with this code.
 */

#ifndef HDF5LIBS_INCLUDE_HDF5LIBS_HDF5FILELAYOUT_HPP_
#define HDF5LIBS_INCLUDE_HDF5LIBS_HDF5FILELAYOUT_HPP_

#include "hdf5libs/HDF5FileLayoutParameters.hpp"

#include "daqdataformats/Fragment.hpp"
#include "daqdataformats/RecordID.hpp"
#include "daqdataformats/SourceID.hpp"
#include "daqdataformats/TimeSliceHeader.hpp"
#include "daqdataformats/TriggerRecordHeader.hpp"
#include "logging/Logging.hpp" // NOTE: if ISSUES ARE DECLARED BEFORE include logging/Logging.hpp, TLOG_DEBUG<<issue wont work.

#include "nlohmann/json.hpp"

#include <cstdint>
#include <iomanip>
#include <limits>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

namespace dunedaq {

ERS_DECLARE_ISSUE(hdf5libs, InvalidRecordName, "Record name " << name << " is unknown.", ((std::string)name))

ERS_DECLARE_ISSUE(hdf5libs,
                  InvalidSequenceDigits,
                  "Record name of type " << name << " must have sequence digits" << digits << ". Resetting that now.",
                  ((std::string)name)((int32_t)digits))

ERS_DECLARE_ISSUE(hdf5libs,
                  FileLayoutSequenceIDsCannotBeZero,
                  "Cannot specify 0 digits for sequence IDs in TriggerRecords. Reverting to " << digits,
                  ((uint64_t)digits)) // NOLINT(build/unsigned)

ERS_DECLARE_ISSUE(hdf5libs,
                  FileLayoutNotEnoughDigitsForPath,
                  "Number " << number << " has more digits than the max specified of " << digits
                            << ". Using natural width.",
                  ((uint64_t)number)((uint64_t)digits)) // NOLINT(build/unsigned)

ERS_DECLARE_ISSUE(hdf5libs,
                  FileLayoutInvalidSubsystem,
                  "Bad File Layout cofiguration: subsystem name " << subsys_name << " is invalid.",
                  ((std::string)subsys_name))

ERS_DECLARE_ISSUE(hdf5libs,
                  FileLayoutUnconfiguredSubsystem,
                  "Requested File Layout for unconfigured subsystem type " << subsys_type << " (" << subsys_name << ")",
                  ((daqdataformats::SourceID::Subsystem)subsys_type)((std::string)subsys_name))

namespace hdf5libs {

class HDF5FileLayout
{
public:
  // The version written. From version 8 on, a fragment's dataset holds only its payload and its
  // FragmentHeader is the dataset's "fragment_header" attribute. Files at or below
  // s_last_legacy_version store no per-record index, so their records are found by scanning
  // dataset paths (read-only support).
  static constexpr uint32_t s_file_layout_version = 8;       // NOLINT(build/unsigned)
  static constexpr uint32_t s_minimum_supported_version = 4; // NOLINT(build/unsigned)
  static constexpr uint32_t s_last_legacy_version = 2;       // NOLINT(build/unsigned)
  static constexpr uint32_t s_first_header_attribute_version = 8; // NOLINT(build/unsigned)
  static constexpr const char* s_fragment_header_attribute_name = "fragment_header";

  /**
   * @brief Constructor from json conf, used in DataWriterModule. Version always most recent.
   */
  explicit HDF5FileLayout(HDF5FileLayoutParameters conf,
                          uint32_t version = s_file_layout_version); // NOLINT(build/unsigned)

  uint32_t get_version() const noexcept // NOLINT(build/unsigned)
  {
    return m_version;
  }

  std::string get_record_name_prefix() const noexcept { return m_conf_params.record_name_prefix; }

  int get_digits_for_record_number() const noexcept { return m_conf_params.digits_for_record_number; }

  int get_digits_for_sequence_number() const noexcept { return m_conf_params.digits_for_sequence_number; }

  std::string get_record_header_dataset_name() const noexcept { return m_conf_params.record_header_dataset_name; }

  std::map<daqdataformats::SourceID::Subsystem, HDF5PathParameters> get_path_params_map() const
  {
    return m_path_params_map;
  }

  HDF5PathParameters get_path_params(daqdataformats::SourceID::Subsystem type) const;

  HDF5FileLayoutParameters get_file_layout_params() const { return m_conf_params; }

  /**
   * @brief get string for record number
   */
  std::string get_record_number_string(uint64_t record_number, // NOLINT(build/unsigned)
                                       daqdataformats::sequence_number_t seq_num = 0) const;

  /**
   * @brief get string for Trigger number
   */
  std::string get_trigger_number_string(daqdataformats::trigger_number_t trig_num,
                                        daqdataformats::sequence_number_t seq_num = 0) const;

  /**
   * @brief get string for TimeSlice number
   */
  std::string get_timeslice_number_string(daqdataformats::timeslice_number_t ts_num) const;

  /**
   * @brief get the correct path for the TriggerRecordHeader
   */
  std::vector<std::string> get_path_elements(const daqdataformats::TriggerRecordHeader& trh) const;

  /**
   * @brief get the correct path for the TimeSliceHeader
   */
  std::vector<std::string> get_path_elements(const daqdataformats::TimeSliceHeader& tsh) const;

  /**
   * @brief get the correct path for the Fragment
   */
  std::vector<std::string> get_path_elements(const daqdataformats::FragmentHeader& fh) const;

  /**
   * @brief Gives the same path as the TriggerRecordHeader and TimeSliceHeader versions above.
   */
  std::vector<std::string> get_record_header_path_elements(const daqdataformats::RecordID& record_id,
                                                           const daqdataformats::SourceID& header_source_id) const;

  /**
   * @brief Gives the same path as the FragmentHeader version above, for a fragment of that record.
   */
  std::vector<std::string> get_fragment_path_elements(const daqdataformats::RecordID& record_id,
                                                      const daqdataformats::SourceID& source_id,
                                                      daqdataformats::FragmentType fragment_type) const;

  /**
   * @brief get the path for the TimeSliceHeader as a single string (e.g. /a/b/c)
   */
  std::string get_path_string(const daqdataformats::TimeSliceHeader& tsh) const;

  /**
   * @brief extract Fragment GeoID given path elements
   */
  daqdataformats::SourceID get_source_id_from_path_elements(std::vector<std::string> const& path_elements) const;

  /**
   * @brief get the full path for a record header dataset based on trig/seq number
   */
  std::string get_record_header_path(uint64_t rec_num, // NOLINT (build/unsigned)
                                     daqdataformats::sequence_number_t seq_num = 0) const;

  /**
   * @brief get the full path for a TriggerRecordHeader dataset based on trig/seq number
   */
  std::string get_trigger_record_header_path(daqdataformats::trigger_number_t trig_num,
                                             daqdataformats::sequence_number_t seq_num = 0) const;

  /**
   * @brief get the full path for a TimesliceHeader dataset based on ts number
   */
  std::string get_timeslice_header_path(daqdataformats::timeslice_number_t ts_num) const;

  /**
   * @brief get the full path for a Fragment dataset based on trig/seq number and element ID
   */
  std::string get_fragment_path(uint64_t trig_num, // NOLINT(build/unsigned)
                                daqdataformats::sequence_number_t seq_num,
                                daqdataformats::SourceID element_id) const;
  /**
   * @brief get the full path for a Fragment dataset based on trig/seq number, give element_id pieces
   */
  std::string get_fragment_path(uint64_t trig_num, // NOLINT(build/unsigned)
                                daqdataformats::sequence_number_t seq_num,
                                daqdataformats::SourceID::Subsystem type,
                                uint32_t element_id) const; // NOLINT(build/unsigned)

  /**
   * @brief get the full path for a Fragment dataset based on trig/seq number, give element_id pieces
   */
  std::string get_fragment_path(uint64_t trig_num, // NOLINT(build/unsigned)
                                daqdataformats::sequence_number_t seq_num,
                                const std::string& typestring,
                                uint32_t element_id) const; // NOLINT(build/unsigned)

  /**
   * @brief get the path for a Fragment type group based on trig/seq number and type
   */
  std::string get_fragment_type_path(uint64_t trig_num, // NOLINT(build/unsigned)
                                     daqdataformats::sequence_number_t seq_num,
                                     daqdataformats::SourceID::Subsystem type) const;

  /**
   * @brief get the path for a Fragment type group based on trig/seq number and type
   */
  std::string get_fragment_type_path(uint64_t trig_num, // NOLINT(build/unsigned)
                                     daqdataformats::sequence_number_t seq_num,
                                     std::string typestring) const;

private:
  /**
   * @brief FileLayout configuration parameters
   */
  HDF5FileLayoutParameters m_conf_params;

  /**
   * @brief version number
   */
  uint32_t m_version; // NOLINT(build/unsigned)

  /**
   * @brief map translation for SourceID::Subsystem to dataset path parameters
   */
  std::map<daqdataformats::SourceID::Subsystem, HDF5PathParameters> m_path_params_map;

  /**
   * @brief map translation for the detector group name to SourceID::Subsystem
   */
  std::map<std::string, daqdataformats::SourceID::Subsystem> m_detector_group_name_to_type_map;

  /**
   * @brief Fill path parameters maps from FileLayoutParams
   */
  void fill_path_params_maps(HDF5FileLayoutParameters const& flp);

  /**
   * @brief Version0 FileLayout parameters, for backward compatibility
   */
  HDF5FileLayoutParameters get_v0_file_layout_params();

  /**
   * @brief Check configuration for any errors.
   */
  void check_config();
};

} // namespace hdf5libs
} // namespace dunedaq

#endif // HDF5LIBS_INCLUDE_HDF5LIBS_HDF5FILELAYOUT_HPP_
