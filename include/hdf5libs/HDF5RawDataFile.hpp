/**
 * @file HDF5RawDataFile.hpp
 *
 * Class for reading out HDF5 files as
 *
 * This is part of the DUNE DAQ Application Framework, copyright 2020.
 * Licensing/copyright details are in the COPYING file that you should have
 * received with this code.
 */

#ifndef HDF5LIBS_INCLUDE_HDF5LIBS_HDF5RAWDATAFILE_HPP_
#define HDF5LIBS_INCLUDE_HDF5LIBS_HDF5RAWDATAFILE_HPP_

// DUNE-DAQ
#include "hdf5libs/HDF5FileLayout.hpp"
#include "hdf5libs/HDF5SourceIDHandler.hpp"

#include "daqdataformats/Fragment.hpp"
#include "daqdataformats/TimeSlice.hpp"
#include "daqdataformats/TriggerRecord.hpp"
#include "logging/Logging.hpp" // NOTE: if ISSUES ARE DECLARED BEFORE include logging/Logging.hpp, TLOG_DEBUG<<issue wont work.

// External Packages
#include <highfive/H5DataSet.hpp>
#include <highfive/H5File.hpp>
#include <highfive/H5Group.hpp>
#include <highfive/H5Object.hpp>
#include <nlohmann/json.hpp>

// System
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <sys/statvfs.h>
#include <utility>
#include <variant>
#include <vector>

namespace dunedaq {

ERS_DECLARE_ISSUE(hdf5libs,
                  DeprecatedUsage,
                  func_name << " is deprecated. " << message,
                  ((std::string)func_name)((std::string)message))

ERS_DECLARE_ISSUE(hdf5libs,
                  FileOpenFailed,
                  "Issue when opening file " << file << ": " << message,
                  ((std::string)file)((std::string)message))

ERS_DECLARE_ISSUE(hdf5libs,
                  IncompatibleOpenFlags,
                  "Issue when opening file " << file << ": "
                                             << "bad open flags " << open_flags,
                  ((std::string)file)((unsigned)open_flags))

ERS_DECLARE_ISSUE(hdf5libs,
                  MissingFileLayout,
                  "No DUNEDAQ FileLayout information available." << " Assigning version " << version,
                  ((uint32_t)version)) // NOLINT(build/unsigned)

ERS_DECLARE_ISSUE(hdf5libs,
                  IncompatibleFileLayoutVersion,
                  "FileLayout version incompatibility. Found version " << version << " but min allowed version is "
                                                                       << min_allowed << " and max allowed version is "
                                                                       << max_allowed,
                  ((uint32_t)version)((uint32_t)min_allowed)((uint32_t)max_allowed)) // NOLINT(build/unsigned)

ERS_DECLARE_ISSUE(hdf5libs,
                  BadRecordType,
                  "Record type attribute " << rt_attr << " does not match file layout config record name prefix "
                                           << rt_fl,
                  ((std::string)rt_attr)((std::string)rt_fl))

ERS_DECLARE_ISSUE(hdf5libs,
                  WrongRecordTypeRequested,
                  "Record type requested " << rname << " does not match file layout config record name prefix "
                                           << rt_fl,
                  ((std::string)rname)((std::string)rt_fl))

ERS_DECLARE_ISSUE(hdf5libs,
                  RecordIDNotFound,
                  "Record ID with record number=" << rec_num << " and sequence number=" << seq_num << " not found.",
                  ((uint64_t)rec_num)((uint16_t)seq_num)) // NOLINT(build/unsigned)

ERS_DECLARE_ISSUE(hdf5libs,
                  SourceIDNotFound,
                  "SourceID " << source_id << " not found in record with record number=" << rec_num
                              << " and sequence number=" << seq_num << ".",
                  ((std::string)source_id)((uint64_t)rec_num)((uint16_t)seq_num)) // NOLINT(build/unsigned)

ERS_DECLARE_ISSUE(hdf5libs,
                  FileCloseFailed,
                  "Issue when closing file " << file << ": " << message,
                  ((std::string)file)((std::string)message))

ERS_DECLARE_ISSUE(hdf5libs, InvalidHDF5Group, "Group " << name << " is invalid.", ((std::string)name))

ERS_DECLARE_ISSUE(hdf5libs,
                  InvalidHDF5Dataset,
                  "The HDF5 Dataset associated with name \"" << data_set << "\" is invalid. (file = " << filename
                                                             << ")",
                  ((std::string)data_set)((std::string)filename))

ERS_DECLARE_ISSUE(hdf5libs, InvalidHDF5Attribute, "Attribute " << name << " not found.", ((std::string)name))

ERS_DECLARE_ISSUE(hdf5libs, HDF5AttributeExists, "Attribute " << name << " already exists.", ((std::string)name))

ERS_DECLARE_ISSUE(hdf5libs,
                  InvalidFragmentTypeString,
                  "Fragment type name \"" << name << "\" does not map to a valid type.",
                  ((std::string)name))

ERS_DECLARE_ISSUE(hdf5libs,
                  InvalidSubdetectorString,
                  "Subdetector name \"" << name << "\" does not map to a valid detector ID.",
                  ((std::string)name))

ERS_DECLARE_ISSUE(hdf5libs,
                  MemoryAllocationFailed,
                  "Failed to allocate " << bytes << " bytes for dataset " << data_set,
                  ((std::string)data_set)((size_t)bytes))

ERS_DECLARE_ISSUE(hdf5libs,
                  FragmentSizeMismatch,
                  "Fragment header of dataset " << data_set << " gives size " << header_size
                                                << " but header and payload are " << stored_size << " bytes",
                  ((std::string)data_set)((size_t)header_size)((size_t)stored_size))

namespace hdf5libs {

// Renames a file atomically without ever replacing an existing file at the new name, even one that
// appears concurrently. Throws std::system_error (code EEXIST if the new name exists); on failure
// the file keeps its old name.
void
rename_without_replacing(const std::string& from, const std::string& to);

/**
 * @brief HDF5RawDataFile is the class responsible
 * for interfacing the DAQ format with the HDF5 file format.
 */
class HDF5RawDataFile
{

public:
  enum
  {
    TLVL_BASIC = 2,
    TLVL_FILE_SIZE = 5
  };

  // define a record number type
  // that is a pair of the trigger record or timeslice number and sequence number
  typedef std::pair<uint64_t, daqdataformats::sequence_number_t> record_id_t; // NOLINT(build/unsigned)
  typedef std::set<record_id_t, std::less<>> record_id_set;

  inline static const std::string s_inprogress_suffix = ".writing";
  inline static const std::string s_fragment_header_attr_name = "fragment_header"; // NOLINT(cert-err58-cpp)

  // Constructor for writing. Throws FileOpenFailed if the in-progress or the final name already
  // exists; an existing file is never appended to, overwritten or replaced.
  HDF5RawDataFile(std::string file_name,
                  daqdataformats::run_number_t run_number,
                  size_t file_index,
                  std::string application_name,
                  HDF5FileLayoutParameters fl_params,
                  HDF5SourceIDHandler::source_id_geo_id_map_t srcid_geoid_map,
                  unsigned compression_level = 0,
                  std::string inprogress_filename_suffix = s_inprogress_suffix,
                  unsigned open_flags = HighFive::File::Excl);

  // constructor for reading and optional writing
  explicit HDF5RawDataFile(const std::string& file_name, bool allow_writing = false);

  // Calls close(); any failure is reported with ers::error, since a destructor must not throw.
  ~HDF5RawDataFile();

  // Finalizes a writable file and renames it to drop the in-progress suffix, never replacing an
  // existing file: if the final name exists, throws FileCloseFailed and the file keeps its
  // in-progress name. The file is always released, even on failure; calling close() again is a
  // no-op. Only get_file_name() may be used after close().
  void close();

  // The name of the file on disk: the in-progress name while open, the final name once closed.
  std::string get_file_name() const { return m_file_ptr ? m_file_ptr->getName() : m_closed_file_name; }
  static std::string get_file_name_extension() { return "hdf5"; }

  size_t get_recorded_size() const noexcept { return m_recorded_size; }
  size_t get_uncompressed_raw_data_size() const noexcept { return m_uncompressed_raw_data_size; }
  size_t get_total_file_size() const noexcept { return m_total_file_size; }
  unsigned get_compression_level() const noexcept { return m_compression_level; }

  std::string get_record_type() const noexcept { return m_record_type; }

  bool is_trigger_record_type() const noexcept { return m_record_type.compare("TriggerRecord") == 0; }
  bool is_timeslice_type() const noexcept { return m_record_type.compare("TimeSlice") == 0; }

  const HDF5FileLayout& get_file_layout() const { return *(m_file_layout_ptr.get()); }

  uint32_t get_version() const // NOLINT(build/unsigned)
  {
    return m_file_layout_ptr->get_version();
  }

  // basic data writing methods
public:
  void write(const daqdataformats::TriggerRecord& tr);
  void write(const daqdataformats::TimeSlice& ts);

private:
  HighFive::Group write(const daqdataformats::TriggerRecordHeader& trh,
                        HDF5SourceIDHandler::source_id_path_map_t& path_map);
  HighFive::Group write(const daqdataformats::TimeSliceHeader& tsh,
                        HDF5SourceIDHandler::source_id_path_map_t& path_map);
  void write(const daqdataformats::Fragment& frag, HDF5SourceIDHandler::source_id_path_map_t& path_map);
  void write_record_contents(HighFive::Group& record_level_group,
                             HDF5SourceIDHandler::source_id_path_map_t& source_id_path_map,
                             const std::vector<std::unique_ptr<daqdataformats::Fragment>>& fragments);

public:
  // attribute writers/getters
  template<typename T>
  void write_attribute(std::string name, T value);
  template<typename T>
  void write_attribute(HighFive::Group& grp, const std::string& name, T value);
  template<typename T>
  void write_attribute(HighFive::DataSet& dset, const std::string& name, T value);

  std::vector<std::string> get_attribute_names();
  template<typename T>
  T get_attribute(const std::string& name);
  template<typename T>
  T get_attribute(const HighFive::Group& grp, const std::string& name);
  template<typename T>
  T get_attribute(const HighFive::DataSet& dset, std::string name);
  // For backwards compatibility with files created before compression_level existed
  template<typename T>
  T get_attribute_if_exists(const std::string& name, const T& default_value);

  std::vector<std::string> get_dataset_paths(std::string top_level_group_name = "");

  // The returned set is owned by this object and cached on first use.
  const record_id_set& get_all_record_ids();
  record_id_set get_all_trigger_record_ids();
  record_id_set get_all_timeslice_ids();

  std::set<uint64_t> get_all_record_numbers(); // NOLINT(build/unsigned)
  std::set<daqdataformats::trigger_number_t> get_all_trigger_record_numbers();
  std::set<daqdataformats::timeslice_number_t> get_all_timeslice_numbers();

  std::vector<std::string> get_record_header_dataset_paths();
  std::vector<std::string> get_trigger_record_header_dataset_paths();
  std::vector<std::string> get_timeslice_header_dataset_paths();

  std::string get_record_header_dataset_path(const record_id_t& rid);
  std::string get_record_header_dataset_path(const uint64_t rec_num, // NOLINT (build/unsigned)
                                             const daqdataformats::sequence_number_t seq_num = 0);
  std::string get_trigger_record_header_dataset_path(const record_id_t& rid);
  std::string get_trigger_record_header_dataset_path(const daqdataformats::trigger_number_t trig_num,
                                                     const daqdataformats::sequence_number_t seq_num = 0);
  std::string get_timeslice_header_dataset_path(const record_id_t& rid);
  std::string get_timeslice_header_dataset_path(const daqdataformats::timeslice_number_t trig_num);

  // get all fragment dataset paths
  std::vector<std::string> get_all_fragment_dataset_paths();

  // get all fragment dataset paths for given record ID
  std::vector<std::string> get_fragment_dataset_paths(const record_id_t& rid);
  std::vector<std::string> get_fragment_dataset_paths(const uint64_t rec_num, // NOLINT (build/unsigned)
                                                      const daqdataformats::sequence_number_t seq_num = 0);

  // get all fragment dataset paths for a Subsystem
  std::vector<std::string> get_fragment_dataset_paths(const daqdataformats::SourceID::Subsystem subsystem);
  std::vector<std::string> get_fragment_dataset_paths(const std::string& subsystem_name);

  // get all fragment dataset paths for a record ID and Subsystem
  std::vector<std::string> get_fragment_dataset_paths(const record_id_t& rid,
                                                      const daqdataformats::SourceID::Subsystem subsystem);
  std::vector<std::string> get_fragment_dataset_paths(const record_id_t& rid, const std::string& subsystem_name);

#if 0
  // get all fragment dataset paths for a SourceID
  std::vector<std::string> get_fragment_dataset_paths(const daqdataformats::SourceID& source_id);
  std::vector<std::string> get_fragment_dataset_paths(const daqdataformats::SourceID::Subsystem type,
  const uint32_t id); // NOLINT(build/unsigned)
  std::vector<std::string> get_fragment_dataset_paths(const std::string& typestring,
  const uint32_t id); // NOLINT(build/unsigned)

  // get a list of all the source ids from a list of fragment dataset paths
  std::set<daqdataformats::SourceID> get_source_ids(std::vector<std::string> const& frag_dataset_paths);
#endif

  HDF5SourceIDHandler::source_id_geo_id_map_t get_srcid_geoid_map() const;

  // get a list of all the geo ids anywhere in the file
  std::set<uint64_t> get_all_geo_ids() const; // NOLINT(build/unsigned)

  // get GeoIDs in a record
  std::set<uint64_t> get_geo_ids(const record_id_t& rid); // NOLINT(build/unsigned)
  std::set<uint64_t> get_geo_ids(const uint64_t rec_num,  // NOLINT(build/unsigned)
                                 const daqdataformats::sequence_number_t seq_num = 0)
  {
    return get_geo_ids(std::make_pair(rec_num, seq_num));
  }
  std::set<uint64_t> get_geo_ids_for_subdetector(const record_id_t& rid, // NOLINT(build/unsigned)
                                                 const detdataformats::DetID::Subdetector subdet);
  std::set<uint64_t> get_geo_ids_for_subdetector(const uint64_t rec_num, // NOLINT(build/unsigned)
                                                 const daqdataformats::sequence_number_t seq_num,
                                                 const detdataformats::DetID::Subdetector subdet)
  {
    return get_geo_ids_for_subdetector(std::make_pair(rec_num, seq_num), subdet);
  }
  std::set<uint64_t> get_geo_ids_for_subdetector(const record_id_t& rid, // NOLINT(build/unsigned)
                                                 const std::string& subdet_name)
  {
    detdataformats::DetID::Subdetector subdet = detdataformats::DetID::string_to_subdetector(subdet_name);
    return get_geo_ids_for_subdetector(rid, subdet);
  }
  std::set<uint64_t> get_geo_ids_for_subdetector(const uint64_t rec_num, // NOLINT(build/unsigned)
                                                 const daqdataformats::sequence_number_t seq_num,
                                                 const std::string& subdet_name)
  {
    return get_geo_ids_for_subdetector(std::make_pair(rec_num, seq_num), subdet_name);
  }

  // get SourceIDs in a record
  std::set<daqdataformats::SourceID> get_source_ids(const record_id_t& rid);
  std::set<daqdataformats::SourceID> get_source_ids(const uint64_t rec_num, // NOLINT(build/unsigned)
                                                    const daqdataformats::sequence_number_t seq_num = 0)
  {
    return get_source_ids(std::make_pair(rec_num, seq_num));
  }

  daqdataformats::SourceID get_record_header_source_id(const record_id_t& rid);
  daqdataformats::SourceID get_record_header_source_id(const uint64_t rec_num, // NOLINT(build/unsigned)
                                                       const daqdataformats::sequence_number_t seq_num = 0)
  {
    return get_record_header_source_id(std::make_pair(rec_num, seq_num));
  }

  std::set<daqdataformats::SourceID> get_fragment_source_ids(const record_id_t& rid);
  std::set<daqdataformats::SourceID> get_fragment_source_ids(const uint64_t rec_num, // NOLINT(build/unsigned)
                                                             const daqdataformats::sequence_number_t seq_num = 0)
  {
    return get_fragment_source_ids(std::make_pair(rec_num, seq_num));
  }

  // get SourceIDs for given subsystem in a record
  std::set<daqdataformats::SourceID> get_source_ids_for_subsystem(const record_id_t& rid,
                                                                  const daqdataformats::SourceID::Subsystem subsystem);
  std::set<daqdataformats::SourceID> get_source_ids_for_subsystem(const record_id_t& rid,
                                                                  const std::string& subsystem_name)
  {
    daqdataformats::SourceID::Subsystem subsys = daqdataformats::SourceID::string_to_subsystem(subsystem_name);
    return get_source_ids_for_subsystem(rid, subsys);
  }
  std::set<daqdataformats::SourceID> get_source_ids_for_subsystem(const uint64_t rec_num, // NOLINT(build/unsigned)
                                                                  const daqdataformats::sequence_number_t seq_num,
                                                                  const daqdataformats::SourceID::Subsystem subsystem)
  {
    return get_source_ids_for_subsystem(std::make_pair(rec_num, seq_num), subsystem);
  }
  std::set<daqdataformats::SourceID> get_source_ids_for_subsystem(const uint64_t rec_num, // NOLINT(build/unsigned)
                                                                  const daqdataformats::sequence_number_t seq_num,
                                                                  const std::string& subsystem_name)
  {
    return get_source_ids_for_subsystem(std::make_pair(rec_num, seq_num), subsystem_name);
  }

  // get SourceIDs for given fragment type in a record
  std::set<daqdataformats::SourceID> get_source_ids_for_fragment_type(const record_id_t& rid,
                                                                      const daqdataformats::FragmentType frag_type);
  std::set<daqdataformats::SourceID> get_source_ids_for_fragment_type(const record_id_t& rid,
                                                                      const std::string& frag_type_name)
  {
    daqdataformats::FragmentType frag_type = daqdataformats::string_to_fragment_type(frag_type_name);
    if (frag_type == daqdataformats::FragmentType::kUnknown)
      throw InvalidFragmentTypeString(ERS_HERE, frag_type_name);
    return get_source_ids_for_fragment_type(rid, frag_type);
  }
  std::set<daqdataformats::SourceID> get_source_ids_for_fragment_type(const uint64_t rec_num, // NOLINT(build/unsigned)
                                                                      const daqdataformats::sequence_number_t seq_num,
                                                                      const daqdataformats::FragmentType frag_type)
  {
    return get_source_ids_for_fragment_type(std::make_pair(rec_num, seq_num), frag_type);
  }
  std::set<daqdataformats::SourceID> get_source_ids_for_fragment_type(const uint64_t rec_num, // NOLINT(build/unsigned)
                                                                      const daqdataformats::sequence_number_t seq_num,
                                                                      const std::string& frag_type_name)
  {
    return get_source_ids_for_fragment_type(std::make_pair(rec_num, seq_num), frag_type_name);
  }

  // get SourceIDs for given fragment type and subdetector in a record
  std::set<daqdataformats::SourceID> get_source_ids_for_fragtype_and_subdetector(const record_id_t& rid,
                                                                                 const std::string& frag_type_name,
                                                                                 const std::string& subdet_name);

  // get SourceIDs for given subdetector in a record
  std::set<daqdataformats::SourceID> get_source_ids_for_subdetector(const record_id_t& rid,
                                                                    const detdataformats::DetID::Subdetector subdet);
  std::set<daqdataformats::SourceID> get_source_ids_for_subdetector(const record_id_t& rid,
                                                                    const std::string& subdet_name)
  {
    detdataformats::DetID::Subdetector subdet = detdataformats::DetID::string_to_subdetector(subdet_name);
    return get_source_ids_for_subdetector(rid, subdet);
  }
  std::set<daqdataformats::SourceID> get_source_ids_for_subdetector(const uint64_t rec_num, // NOLINT(build/unsigned)
                                                                    const daqdataformats::sequence_number_t seq_num,
                                                                    const detdataformats::DetID::Subdetector subdet)
  {
    return get_source_ids_for_subdetector(std::make_pair(rec_num, seq_num), subdet);
  }
  std::set<daqdataformats::SourceID> get_source_ids_for_subdetector(const uint64_t rec_num, // NOLINT(build/unsigned)
                                                                    const daqdataformats::sequence_number_t seq_num,
                                                                    const std::string& subdet_name)
  {
    return get_source_ids_for_subdetector(std::make_pair(rec_num, seq_num), subdet_name);
  }

#if 0
  // get SourceIDs for a system type
  std::set<daqdataformats::SourceID> get_source_ids(const daqdataformats::SourceID::Subsystem type)
  {
    return get_source_ids(get_fragment_dataset_paths(type));
  }
  std::set<daqdataformats::SourceID> get_source_ids(const std::string& typestring)
  {
    return get_source_ids(get_fragment_dataset_paths(typestring));
  }
#endif

  // Throws InvalidHDF5Dataset if the dataset is invalid.
  HighFive::DataSet get_valid_dataset(const std::string& dataset_path);

  std::unique_ptr<char[]> get_dataset_raw_data(const std::string& dataset_path);

  std::unique_ptr<daqdataformats::Fragment> get_frag_ptr(const std::string& dataset_name);
  std::unique_ptr<daqdataformats::TriggerRecordHeader> get_trh_ptr(const std::string& dataset_name);
  std::unique_ptr<daqdataformats::TimeSliceHeader> get_tsh_ptr(const std::string& dataset_name);

  std::unique_ptr<daqdataformats::Fragment> get_frag_ptr(const record_id_t& rid,
                                                         const daqdataformats::SourceID& source_id);
  std::unique_ptr<daqdataformats::Fragment> get_frag_ptr(const uint64_t rec_num, // NOLINT(build/unsigned)
                                                         const daqdataformats::sequence_number_t seq_num,
                                                         const daqdataformats::SourceID& source_id);
  std::unique_ptr<daqdataformats::Fragment> get_frag_ptr(const record_id_t& rid,
                                                         const daqdataformats::SourceID::Subsystem type,
                                                         const uint32_t id);     // NOLINT(build/unsigned)
  std::unique_ptr<daqdataformats::Fragment> get_frag_ptr(const uint64_t rec_num, // NOLINT(build/unsigned)
                                                         const daqdataformats::sequence_number_t seq_num,
                                                         const daqdataformats::SourceID::Subsystem type,
                                                         const uint32_t id); // NOLINT(build/unsigned)
  std::unique_ptr<daqdataformats::Fragment> get_frag_ptr(const record_id_t& rid,
                                                         const std::string& typestring,
                                                         const uint32_t id);     // NOLINT(build/unsigned)
  std::unique_ptr<daqdataformats::Fragment> get_frag_ptr(const uint64_t rec_num, // NOLINT(build/unsigned)
                                                         const daqdataformats::sequence_number_t seq_num,
                                                         const std::string& typestring,
                                                         const uint32_t id); // NOLINT(build/unsigned)

  std::unique_ptr<daqdataformats::Fragment> get_frag_ptr(const record_id_t& rid,
                                                         const uint64_t geo_id); // NOLINT(build/unsigned)
  std::unique_ptr<daqdataformats::Fragment> get_frag_ptr(const uint64_t rec_num, // NOLINT(build/unsigned)
                                                         const daqdataformats::sequence_number_t seq_num,
                                                         const uint64_t geo_id); // NOLINT(build/unsigned)

  daqdataformats::FragmentHeader get_frag_header(const std::string& dataset_name);
  daqdataformats::FragmentHeader get_frag_header(const record_id_t& rid, const daqdataformats::SourceID& source_id);

  std::unique_ptr<daqdataformats::TriggerRecordHeader> get_trh_ptr(const record_id_t& rid);
  std::unique_ptr<daqdataformats::TriggerRecordHeader> get_trh_ptr(const daqdataformats::trigger_number_t trig_num,
                                                                   const daqdataformats::sequence_number_t seq_num = 0)
  {
    return get_trh_ptr(std::make_pair(trig_num, seq_num));
  }

  std::unique_ptr<daqdataformats::TimeSliceHeader> get_tsh_ptr(const record_id_t& rid);
  std::unique_ptr<daqdataformats::TimeSliceHeader> get_tsh_ptr(const daqdataformats::timeslice_number_t ts_num)
  {
    return get_tsh_ptr(std::make_pair(ts_num, 0));
  }

  daqdataformats::TriggerRecord get_trigger_record(const record_id_t& rid);
  daqdataformats::TriggerRecord get_trigger_record(const daqdataformats::trigger_number_t trig_num,
                                                   const daqdataformats::sequence_number_t seq_num = 0)
  {
    return get_trigger_record(std::make_pair(trig_num, seq_num));
  }

  daqdataformats::TimeSlice get_timeslice(const daqdataformats::timeslice_number_t ts_num);
  daqdataformats::TimeSlice get_timeslice(const record_id_t& rid) { return get_timeslice(rid.first); }

  std::vector<uint64_t> get_geo_ids_for_source_id(const record_id_t& rid, // NOLINT(build/unsigned)
                                                  const daqdataformats::SourceID& source_id);

  daqdataformats::SourceID get_source_id_for_geo_id(const record_id_t& rid,
                                                    const uint64_t geo_id); // NOLINT(build/unsigned)

  bool timeslice_already_exists(const daqdataformats::TimeSlice& timeslice) const
  {
    const std::string& timeslice_header_path{ m_file_layout_ptr->get_path_string(timeslice.get_header()) };
    return m_file_ptr->exist(timeslice_header_path);
  }

private:
  struct FreeDeleter
  {
    void operator()(void* ptr) const noexcept { std::free(ptr); } // NOLINT(cppcoreguidelines-no-malloc)
  };
  using malloc_buffer_t = std::unique_ptr<char[], FreeDeleter>; // NOLINT(modernize-avoid-c-arrays)

  HDF5RawDataFile(const HDF5RawDataFile&) = delete;
  HDF5RawDataFile& operator=(const HDF5RawDataFile&) = delete;
  HDF5RawDataFile(HDF5RawDataFile&&) = delete;
  HDF5RawDataFile& operator=(HDF5RawDataFile&&) = delete;

  std::unique_ptr<HighFive::File> m_file_ptr;
  std::unique_ptr<HDF5FileLayout> m_file_layout_ptr;
  std::string m_bare_file_name;
  std::string m_closed_file_name; // The file's name after close(): normally the bare name.
  unsigned m_compression_level;
  unsigned m_open_flags;

  // Total size of data being written
  size_t m_recorded_size;
  size_t m_uncompressed_raw_data_size;
  size_t m_total_file_size;
  std::string m_record_type;

  // file layout writing/reading
  void write_file_layout();
  void read_file_layout();
  void check_file_layout();

  // checking function
  void check_record_type(std::string);

  // writing to datasets
  std::tuple<size_t, std::string, HighFive::Group> do_write(std::vector<std::string> const&,
                                                            const char*,
                                                            size_t,
                                                            unsigned compression_level,
                                                            const std::string& header_name = "",
                                                            const char* header_ptr = nullptr,
                                                            size_t header_size_bytes = 0);

  // unpacking groups when reading
  void explore_subgroup(const HighFive::Group& parent_group,
                        std::string relative_path,
                        std::vector<std::string>& path_list);

  // adds record-level information to caches, if needed
  void add_record_level_info_to_caches_if_needed(record_id_t rid);

  // Writes the closing attributes that are not already present, then flushes.
  void write_closing_attributes();

  // A dataset read into a buffer allocated with std::malloc, which a Fragment can take over.
  malloc_buffer_t get_dataset_raw_data_malloc(const std::string& dataset_path);

  void throw_if_record_id_not_found(const record_id_t& rid);

  // Dataset path of a SourceID in an already-cached record; throws SourceIDNotFound if absent.
  const std::string& get_cached_source_id_path(const record_id_t& rid, const daqdataformats::SourceID& source_id) const;

  // caches of full-file and record-specific information
  record_id_set m_all_record_ids_in_file;
  HDF5SourceIDHandler::source_id_geo_id_map_t m_file_level_source_id_geo_id_map;
  std::map<record_id_t, std::set<daqdataformats::SourceID>> m_source_id_cache;
  std::map<record_id_t, daqdataformats::SourceID> m_record_header_source_id_cache;
  std::map<record_id_t, std::set<daqdataformats::SourceID>> m_fragment_source_id_cache;
  std::map<record_id_t, HDF5SourceIDHandler::source_id_path_map_t> m_source_id_path_cache;
  std::map<record_id_t, HDF5SourceIDHandler::source_id_geo_id_map_t> m_source_id_geo_id_cache;
  std::map<record_id_t, HDF5SourceIDHandler::subsystem_source_id_map_t> m_subsystem_source_id_cache;
  std::map<record_id_t, HDF5SourceIDHandler::fragment_type_source_id_map_t> m_fragment_type_source_id_cache;
  std::map<record_id_t, HDF5SourceIDHandler::subdetector_source_id_map_t> m_subdetector_source_id_cache;
};

// HDF5RawDataFile attribute writers/getters definitions
template<typename T>
void
HDF5RawDataFile::write_attribute(std::string name, T value)
{
  if (!m_file_ptr->hasAttribute(name))
    m_file_ptr->createAttribute(name, value);
  else
    ers::warning(HDF5AttributeExists(ERS_HERE, name));
}

template<typename T>
void
HDF5RawDataFile::write_attribute(HighFive::Group& grp, const std::string& name, T value)
{
  if (!(grp.hasAttribute(name)))
    grp.createAttribute<T>(name, value);
  else
    ers::warning(HDF5AttributeExists(ERS_HERE, name));
}

template<typename T>
void
HDF5RawDataFile::write_attribute(HighFive::DataSet& dset, const std::string& name, T value)
{
  if (!dset.hasAttribute(name))
    dset.createAttribute<T>(name, value);
  else
    ers::warning(HDF5AttributeExists(ERS_HERE, name));
}

template<typename T>
T
HDF5RawDataFile::get_attribute(const std::string& name)
{
  if (!m_file_ptr->hasAttribute(name)) {
    throw InvalidHDF5Attribute(ERS_HERE, name);
  }
  auto attr = m_file_ptr->getAttribute(name);
  T value;
  attr.read(value);
  return value;
}

template<typename T>
T
HDF5RawDataFile::get_attribute_if_exists(const std::string& name, const T& default_value)
{
  if (!m_file_ptr->hasAttribute(name)) {
    TLOG_DEBUG(7) << "Debug: Attribute \"" << name << "\" not found. Defaulting to " << default_value;
    return default_value;
  }
  auto attr = m_file_ptr->getAttribute(name);
  T value;
  attr.read(value);
  TLOG_DEBUG(7) << "Debug: Attribute \"" << name << "\" found. Value: " << value;
  return value;
}

template<typename T>
T
HDF5RawDataFile::get_attribute(const HighFive::Group& grp, const std::string& name)
{
  if (!(grp.hasAttribute(name))) {
    throw InvalidHDF5Attribute(ERS_HERE, name);
  }
  auto attr = grp.getAttribute(name);
  T value;
  attr.read(value);
  return value;
}

template<typename T>
T
HDF5RawDataFile::get_attribute(const HighFive::DataSet& dset, std::string name)
{
  if (!dset.hasAttribute(name)) {
    throw InvalidHDF5Attribute(ERS_HERE, name);
  }
  auto attr = dset.getAttribute(name);
  T value;
  attr.read(value);
  return value;
}

} // namespace hdf5libs

} // namespace dunedaq

#endif // HDF5LIBS_INCLUDE_HDF5LIBS_HDF5RAWDATAFILE_HPP_

// Local Variables:
// c-basic-offset: 2
// End:
