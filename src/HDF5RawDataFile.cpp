/**
 * This is part of the DUNE DAQ Application Framework, copyright 2020.
 * Licensing/copyright details are in the COPYING file that you should have
 * received with this code.
 *
 */

#include "hdf5libs/HDF5RawDataFile.hpp"

#include "logging/Logging.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

namespace dunedaq {
namespace hdf5libs {

constexpr uint32_t MAX_FILELAYOUT_VERSION = 4294967295; // NOLINT(build/unsigned)

namespace {
// Looks up a key in one of the per-record cache maps without inserting into it.
template<typename MapType>
typename MapType::mapped_type
value_or_empty(const MapType& the_map, const typename MapType::key_type& key)
{
  const auto iter = the_map.find(key);
  return (iter == the_map.end()) ? typename MapType::mapped_type{} : iter->second;
}
} // namespace ""

// Uses renameat2 with RENAME_NOREPLACE, falling back to link() + unlink() on filesystems without it.
void
rename_without_replacing(const std::string& from, const std::string& to)
{
  if (::renameat2(AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), RENAME_NOREPLACE) == 0) {
    return;
  }
  int error = errno;
  if (error == EINVAL || error == ENOSYS || error == ENOTSUP) {
    // The filesystem doesn't support RENAME_NOREPLACE (e.g. NFS); link() also fails if the new name exists.
    if (::link(from.c_str(), to.c_str()) == 0) {
      if (::unlink(from.c_str()) != 0) {
        throw std::system_error(
          errno, std::generic_category(), "renamed " + from + " to " + to + " but could not remove the old name");
      }
      return;
    }
    error = errno;
  }
  throw std::system_error(error, std::generic_category(), "could not rename " + from + " to " + to);
}

/**
 * @brief Constructor for writing a new file
 */
HDF5RawDataFile::HDF5RawDataFile(const std::string file_name,
                                 const daqdataformats::run_number_t run_number,
                                 const size_t file_index,
                                 const std::string application_name,
                                 const HDF5FileLayoutParameters fl_params,
                                 const HDF5SourceIDHandler::source_id_geo_id_map_t srcid_geoid_map,
                                 const unsigned compression_level,
                                 const std::string inprogress_filename_suffix,
                                 const unsigned open_flags)
  : m_bare_file_name(file_name)
  , m_compression_level(compression_level)
  , m_open_flags(open_flags)
{

  // check and make sure that the file isn't ReadOnly
  if (m_open_flags == HighFive::File::ReadOnly) {
    throw IncompatibleOpenFlags(ERS_HERE, file_name, m_open_flags);
  }

  auto filename_to_open = m_bare_file_name + inprogress_filename_suffix;

  // Never start a file that could not get its final name without replacing an existing one.
  if (filename_to_open != m_bare_file_name && std::filesystem::exists(m_bare_file_name)) {
    throw FileOpenFailed(
      ERS_HERE, filename_to_open, "a file with the final name " + m_bare_file_name + " already exists");
  }

  // do the file open
  try {
    m_file_ptr.reset(new HighFive::File(filename_to_open, m_open_flags));
  } catch (std::exception const& excpt) {
    throw FileOpenFailed(ERS_HERE, filename_to_open, excpt.what());
  }

  m_recorded_size = 0;
  m_uncompressed_raw_data_size = 0;
  m_total_file_size = 0;

  size_t file_creation_timestamp =
    std::chrono::duration_cast<std::chrono::milliseconds>(system_clock::now().time_since_epoch()).count();

  TLOG_DEBUG(TLVL_BASIC) << "Created HDF5 file (" << file_name << ") at time " << file_creation_timestamp << " .";

  // write some file attributes
  write_attribute("run_number", run_number);
  write_attribute("file_index", file_index);
  write_attribute("creation_timestamp", file_creation_timestamp);
  write_attribute("application_name", application_name);

  // set the file layout contents
  m_file_layout_ptr.reset(new HDF5FileLayout(fl_params));
  write_file_layout();

  // write the SourceID-related attributes
  // HDF5SourceIDHandler::populate_source_id_geo_id_map(srcid_geoid_map, m_file_level_source_id_geo_id_map);
  m_file_level_source_id_geo_id_map = srcid_geoid_map;
  HDF5SourceIDHandler::store_file_level_geo_id_info(*m_file_ptr, m_file_level_source_id_geo_id_map);

  // write the record type
  m_record_type = fl_params.record_name_prefix;
  write_attribute("record_type", m_record_type);

  // write the compression level
  write_attribute("compression_level", m_compression_level);
}

HDF5RawDataFile::~HDF5RawDataFile()
{
  try {
    close();
  } catch (std::exception const& excpt) {
    ers::error(FileCloseFailed(ERS_HERE, m_bare_file_name, excpt.what()));
  } catch (...) { // NOLINT(runtime/exceptions)
    // A destructor must not throw, whatever close() throws.
    ers::error(FileCloseFailed(ERS_HERE, m_bare_file_name, "unknown exception"));
  }
}

void
HDF5RawDataFile::write_closing_attributes()
{
  if (!m_file_ptr->hasAttribute("recorded_size")) {
    write_attribute("recorded_size", m_recorded_size);
  }

  if (!m_file_ptr->hasAttribute("uncompressed_raw_data_size")) {
    write_attribute("uncompressed_raw_data_size", m_uncompressed_raw_data_size);
  }

  if (!m_file_ptr->hasAttribute("total_file_size")) {
    write_attribute("total_file_size", m_total_file_size);
  }

  if (!m_file_ptr->hasAttribute("closing_timestamp")) {
    size_t file_closing_timestamp =
      std::chrono::duration_cast<std::chrono::milliseconds>(system_clock::now().time_since_epoch()).count();
    write_attribute("closing_timestamp", file_closing_timestamp);
  }

  m_file_ptr->flush();
}

void
HDF5RawDataFile::close()
{
  if (m_file_ptr == nullptr) {
    return;
  }

  const bool writable = (m_open_flags != HighFive::File::ReadOnly);
  const std::string open_file_name = m_file_ptr->getName();

  if (writable) {
    std::optional<std::string> finalize_error;
    try {
      write_closing_attributes();
    } catch (std::exception const& excpt) {
      finalize_error = excpt.what();
    } catch (...) { // NOLINT(runtime/exceptions)
      // Any failure must still release the file below, so nothing may escape here.
      finalize_error = "unknown exception";
    }
    if (finalize_error) {
      // Release the file so that a failed close is not retried; the in-progress name stays on disk.
      m_file_ptr.reset();
      m_closed_file_name = open_file_name;
      throw FileCloseFailed(ERS_HERE, open_file_name, "could not finalize the file: " + *finalize_error);
    }
  }

  m_file_ptr.reset();
  m_closed_file_name = open_file_name;

  // Rename the file to the bare name, if needed, never replacing an existing file.
  if (writable && open_file_name != m_bare_file_name) {
    try {
      rename_without_replacing(open_file_name, m_bare_file_name);
    } catch (std::system_error const& excpt) {
      const std::string reason = (excpt.code() == std::errc::file_exists)
                                   ? "the final name " + m_bare_file_name + " already exists"
                                   : excpt.what();
      throw FileCloseFailed(ERS_HERE, open_file_name, reason + "; the file keeps its in-progress name");
    }
    m_closed_file_name = m_bare_file_name;
  }
}

/**
 * @brief Fetch the list of all file-level Attribute names.
 */
std::vector<std::string>
HDF5RawDataFile::HDF5RawDataFile::get_attribute_names()
{
  return m_file_ptr->listAttributeNames();
}

/**
 * @brief Write a TriggerRecord to the file.
 */
void
HDF5RawDataFile::write(const daqdataformats::TriggerRecord& tr)
{
  // the source_id_path map that we will build up as we write the TR header
  // and fragments (and then write the map into the HDF5 TR_record Group)
  HDF5SourceIDHandler::source_id_path_map_t source_id_path_map;

  // write the record header into the HDF5 file/group
  HighFive::Group record_level_group = write(tr.get_header_ref(), source_id_path_map);

  write_record_contents(record_level_group, source_id_path_map, tr.get_fragments_ref());
}

/**
 * @brief Write a TimeSlice to the file.
 */
void
HDF5RawDataFile::write(const daqdataformats::TimeSlice& ts)
{
  // the source_id_path map that we will build up as we write the TR header
  // and fragments (and then write the map into the HDF5 TR_record Group)
  HDF5SourceIDHandler::source_id_path_map_t source_id_path_map;

  // write the record header into the HDF5 file/group
  HighFive::Group record_level_group = write(ts.get_header(), source_id_path_map);

  write_record_contents(record_level_group, source_id_path_map, ts.get_fragments_ref());
}

/**
 * @brief Write a record's fragments and store the record-level SourceID maps.
 */
void
HDF5RawDataFile::write_record_contents(HighFive::Group& record_level_group,
                                       HDF5SourceIDHandler::source_id_path_map_t& source_id_path_map,
                                       const std::vector<std::unique_ptr<daqdataformats::Fragment>>& fragments)
{
  HDF5SourceIDHandler::fragment_type_source_id_map_t fragment_type_source_id_map;
  HDF5SourceIDHandler::subdetector_source_id_map_t subdetector_source_id_map;

  // store the SourceID of the record header in the HDF5 file/group
  // (since there should only be one entry in the map at this point, we'll take advantage of that...)
  for (auto const& source_id_path : source_id_path_map) {
    HDF5SourceIDHandler::store_record_header_source_id(record_level_group, source_id_path.first);
  }

  // write all of the fragments into the HDF5 file/group
  for (auto const& frag_ptr : fragments) {
    write(*frag_ptr, source_id_path_map);
    HDF5SourceIDHandler::add_fragment_type_source_id_to_map(
      fragment_type_source_id_map, frag_ptr->get_fragment_type(), frag_ptr->get_element_id());
    HDF5SourceIDHandler::add_subdetector_source_id_to_map(
      subdetector_source_id_map,
      static_cast<detdataformats::DetID::Subdetector>(frag_ptr->get_detector_id()),
      frag_ptr->get_element_id());
  }

  // store all of the record-level maps in the HDF5 file/group
  HDF5SourceIDHandler::store_record_level_path_info(record_level_group, source_id_path_map);
  HDF5SourceIDHandler::store_record_level_fragment_type_map(record_level_group, fragment_type_source_id_map);
  HDF5SourceIDHandler::store_record_level_subdetector_map(record_level_group, subdetector_source_id_map);
}

/**
 * @brief Write a TriggerRecordHeader to the file.
 */
HighFive::Group
HDF5RawDataFile::write(const daqdataformats::TriggerRecordHeader& trh,
                       HDF5SourceIDHandler::source_id_path_map_t& path_map)
{
  std::tuple<size_t, std::string, HighFive::Group> write_results =
    do_write(m_file_layout_ptr->get_path_elements(trh),
             static_cast<const char*>(trh.get_storage_location()),
             trh.get_total_size_bytes(),
             m_compression_level);
  m_recorded_size += std::get<0>(write_results);
  HDF5SourceIDHandler::add_source_id_path_to_map(path_map, trh.get_header().element_id, std::get<1>(write_results));
  return std::get<2>(write_results);
}

/**
 * @brief Write a TimeSliceHeader to the file.
 */
HighFive::Group
HDF5RawDataFile::write(const daqdataformats::TimeSliceHeader& tsh, HDF5SourceIDHandler::source_id_path_map_t& path_map)
{
  std::tuple<size_t, std::string, HighFive::Group> write_results = do_write(m_file_layout_ptr->get_path_elements(tsh),
                                                                            (const char*)(&tsh),
                                                                            sizeof(daqdataformats::TimeSliceHeader),
                                                                            m_compression_level);
  m_recorded_size += std::get<0>(write_results);
  HDF5SourceIDHandler::add_source_id_path_to_map(path_map, tsh.element_id, std::get<1>(write_results));
  return std::get<2>(write_results);
}

/**
 * @brief Write a Fragment to the file.
 */
void
HDF5RawDataFile::write(const daqdataformats::Fragment& frag, HDF5SourceIDHandler::source_id_path_map_t& path_map)
{
  std::tuple<size_t, std::string, HighFive::Group> write_results =
    do_write(m_file_layout_ptr->get_path_elements(frag.get_header()),
             static_cast<const char*>(frag.get_data()),
             frag.get_data_size(),
             m_compression_level,
             s_fragment_header_attr_name,
             static_cast<const char*>(frag.get_storage_location()),
             sizeof(daqdataformats::FragmentHeader));

  m_recorded_size += std::get<0>(write_results);

  daqdataformats::SourceID source_id = frag.get_element_id();
  HDF5SourceIDHandler::add_source_id_path_to_map(path_map, source_id, std::get<1>(write_results));
}

/**
 * @brief write the file layout
 */
void
HDF5RawDataFile::write_file_layout()
{
  auto fl_json = m_file_layout_ptr->get_file_layout_params().to_json();
  write_attribute("filelayout_params", fl_json.dump());
  write_attribute("filelayout_version", m_file_layout_ptr->get_version());
}

/**
 * @brief write bytes to a dataset in the file, at the appropriate path, optionally
 * with a header attribute.
 */
std::tuple<size_t, std::string, HighFive::Group>
HDF5RawDataFile::do_write(std::vector<std::string> const& group_and_dataset_path_elements,
                          const char* raw_data_ptr,
                          size_t raw_data_size_bytes,
                          unsigned compression_level,
                          const std::string& header_name,
                          const char* header_ptr,
                          size_t header_size_bytes)
{
  const std::string dataset_name = group_and_dataset_path_elements.back();

  // create top level group if needed
  std::string const& top_level_group_name = group_and_dataset_path_elements.at(0);
  if (!m_file_ptr->exist(top_level_group_name))
    m_file_ptr->createGroup(top_level_group_name);

  // setup sub_group to work with
  HighFive::Group sub_group = m_file_ptr->getGroup(top_level_group_name);
  if (!sub_group.isValid()) {
    throw InvalidHDF5Group(ERS_HERE, top_level_group_name);
  }
  HighFive::Group top_level_group = sub_group;

  // Create the remaining subgroups
  for (size_t idx = 1; idx < group_and_dataset_path_elements.size() - 1; ++idx) {
    // group_dataset.size()-1 because the last element is the dataset
    std::string const& child_group_name = group_and_dataset_path_elements[idx];
    if (child_group_name.empty()) {
      throw InvalidHDF5Group(ERS_HERE, child_group_name);
    }
    if (!sub_group.exist(child_group_name)) {
      sub_group.createGroup(child_group_name);
    }
    HighFive::Group child_group = sub_group.getGroup(child_group_name);
    if (!child_group.isValid()) {
      throw InvalidHDF5Group(ERS_HERE, child_group_name);
    }
    sub_group = child_group;
  }

  // Create dataset
  HighFive::DataSpace data_space = HighFive::DataSpace({ raw_data_size_bytes, 1 });
  HighFive::DataSetCreateProps data_set_create_props;
  HighFive::DataSetAccessProps data_set_access_props;

  if (compression_level > 0 && raw_data_size_bytes > 0) {
    std::vector<hsize_t> chunk_size = { raw_data_size_bytes, 1 };
    data_set_create_props.add(HighFive::Chunking(chunk_size));
    data_set_create_props.add(HighFive::Deflate(compression_level));
  }

  m_uncompressed_raw_data_size += raw_data_size_bytes + header_size_bytes;

  auto data_set = sub_group.createDataSet<char>(dataset_name, data_space, data_set_create_props, data_set_access_props);

  if (data_set.isValid()) {
    if (header_ptr != nullptr) {
      data_set.createAttribute<char>(header_name, HighFive::DataSpace({ header_size_bytes })).write_raw(header_ptr);
    }
    data_set.write_raw(raw_data_ptr);
    m_total_file_size = m_file_ptr->getFileSize();
    m_file_ptr->flush();
    return std::make_tuple(data_set.getStorageSize() + header_size_bytes, data_set.getPath(), top_level_group);
  } else {
    throw InvalidHDF5Dataset(ERS_HERE, dataset_name, m_file_ptr->getName());
  }
}

/**
 * @brief Constructor for reading (and optionally writing) a file
 */
HDF5RawDataFile::HDF5RawDataFile(const std::string& file_name, bool allow_writing)
  : m_open_flags(HighFive::File::ReadOnly)
{
  if (allow_writing) {
    m_open_flags = HighFive::File::ReadWrite;
  }
  m_bare_file_name = file_name;
  size_t pos = m_bare_file_name.rfind(s_inprogress_suffix);
  if (pos != std::string::npos) {
    m_bare_file_name.erase(pos);
  }

  // do the file open
  try {
    m_file_ptr = std::make_unique<HighFive::File>(file_name, m_open_flags);
  } catch (std::exception const& excpt) {
    throw FileOpenFailed(ERS_HERE, file_name, excpt.what());
  }

  if (m_file_ptr->hasAttribute("recorded_size"))
    m_recorded_size = get_attribute<size_t>("recorded_size");
  else
    m_recorded_size = 0;

  if (m_file_ptr->hasAttribute("uncompressed_raw_data_size"))
    m_uncompressed_raw_data_size = get_attribute<size_t>("uncompressed_raw_data_size");
  else
    m_uncompressed_raw_data_size = 0;

  if (m_file_ptr->hasAttribute("total_file_size"))
    m_total_file_size = get_attribute<size_t>("total_file_size");
  else
    m_total_file_size = 0;

  if (m_file_ptr->hasAttribute("compression_level"))
    m_compression_level = get_attribute<unsigned>("compression_level");
  else
    m_compression_level = 0;

  read_file_layout();

  if (m_file_ptr->hasAttribute("record_type"))
    m_record_type = get_attribute<std::string>("record_type");
  else
    m_record_type = m_file_layout_ptr->get_record_name_prefix();

  check_file_layout();

  // HDF5SourceIDHandler operations need to come *after* read_file_layout()
  // because they count on the filelayout_version, which is set in read_file_layout().
  HDF5SourceIDHandler sid_handler(get_version());
  sid_handler.fetch_file_level_geo_id_info(*m_file_ptr, m_file_level_source_id_geo_id_map);
}

void
HDF5RawDataFile::read_file_layout()
{
  HDF5FileLayoutParameters fl_params;
  uint32_t version = 0; // NOLINT(build/unsigned)

  std::string fl_str;
  try {
    fl_str = get_attribute<std::string>("filelayout_params");
    nlohmann::json fl_json = nlohmann::json::parse(fl_str);
    fl_params = HDF5FileLayoutParameters(fl_json);

    version = get_attribute<uint32_t>("filelayout_version"); // NOLINT(build/unsigned)

  } catch (InvalidHDF5Attribute const&) {
    ers::info(MissingFileLayout(ERS_HERE, version));
  }

  // now reset the HDF5Filelayout object
  m_file_layout_ptr.reset(new HDF5FileLayout(fl_params, version));
}

void
HDF5RawDataFile::check_file_layout()
{
  if (get_version() < 2)
    return;

  std::string record_type = get_attribute<std::string>("record_type");
  if (record_type.compare(m_file_layout_ptr->get_record_name_prefix()) != 0)
    throw BadRecordType(ERS_HERE, record_type, m_file_layout_ptr->get_record_name_prefix());
}

void
HDF5RawDataFile::check_record_type(std::string rt_name)
{
  if (get_version() < 2)
    return;

  if (m_file_layout_ptr->get_record_name_prefix().compare(rt_name) != 0)
    throw WrongRecordTypeRequested(ERS_HERE, rt_name, m_file_layout_ptr->get_record_name_prefix());
}

// HDF5 Utility function to recursively traverse a file
void
HDF5RawDataFile::explore_subgroup(const HighFive::Group& parent_group,
                                  std::string relative_path,
                                  std::vector<std::string>& path_list)
{
  if (relative_path.size() > 0 && relative_path.compare(relative_path.size() - 1, 1, "/") == 0)
    relative_path.pop_back();

  std::vector<std::string> childNames = parent_group.listObjectNames();

  for (auto& child_name : childNames) {
    std::string full_path = relative_path + "/" + child_name;
    HighFive::ObjectType child_type = parent_group.getObjectType(child_name);

    if (child_type == HighFive::ObjectType::Dataset) {
      path_list.push_back(full_path);
    } else if (child_type == HighFive::ObjectType::Group) {
      HighFive::Group child_group = parent_group.getGroup(child_name);
      // start the recusion
      std::string new_path = relative_path + "/" + child_name;
      explore_subgroup(child_group, new_path, path_list);
    }
  }
}

void
HDF5RawDataFile::add_record_level_info_to_caches_if_needed(record_id_t rid)
{
  // we should probably check that all relevant caches have an entry for the
  // specified record ID, but we will just check one, in the interest of
  // performance, and trust the "else" part of this routine to fill in *all*
  // of the appropriate caches
  if (m_source_id_path_cache.count(rid) != 0) {
    return;
  }

  // create the handler to do the work
  HDF5SourceIDHandler sid_handler(get_version());

  // determine the HDF5 Group that corresponds to the specified record
  std::string record_level_group_name = m_file_layout_ptr->get_record_number_string(rid.first, rid.second);
  HighFive::Group record_group = m_file_ptr->getGroup(record_level_group_name);
  if (!record_group.isValid()) {
    throw InvalidHDF5Group(ERS_HERE, record_level_group_name);
  }

  // start with a copy of the file-level source-id-to-geo-id map and give the
  // handler an opportunity to add any record-level additions
  HDF5SourceIDHandler::source_id_geo_id_map_t local_source_id_geo_id_map = m_file_level_source_id_geo_id_map;
  sid_handler.fetch_record_level_geo_id_info(record_group, local_source_id_geo_id_map);

  // fetch the record-level source-id-to-path map
  HDF5SourceIDHandler::source_id_path_map_t source_id_path_map;
  sid_handler.fetch_source_id_path_info(record_group, source_id_path_map);

  // fetch the record-level fragment-type-to-source-id map
  HDF5SourceIDHandler::fragment_type_source_id_map_t fragment_type_source_id_map;
  sid_handler.fetch_fragment_type_source_id_info(record_group, fragment_type_source_id_map);

  // fetch the record-level subdetector-to-source-id map
  HDF5SourceIDHandler::subdetector_source_id_map_t subdetector_source_id_map;
  sid_handler.fetch_subdetector_source_id_info(record_group, subdetector_source_id_map);

  // loop through the source-id-to-path map to create various lists of SourceIDs in the record
  daqdataformats::SourceID rh_sid = sid_handler.fetch_record_header_source_id(record_group);
  std::set<daqdataformats::SourceID> full_source_id_set;
  std::set<daqdataformats::SourceID> fragment_source_id_set;
  HDF5SourceIDHandler::subsystem_source_id_map_t subsystem_source_id_map;
  for (auto const& source_id_path : source_id_path_map) {
    full_source_id_set.insert(source_id_path.first);
    if (source_id_path.first != rh_sid) {
      fragment_source_id_set.insert(source_id_path.first);
    }
    HDF5SourceIDHandler::add_subsystem_source_id_to_map(
      subsystem_source_id_map, source_id_path.first.subsystem, source_id_path.first);
  }

  // note that even if the "fetch" methods above fail to add anything to the specified
  // maps, the maps will still be valid (though, possibly empty), and once we add them
  // to the caches here, we will be assured that lookups from the caches will not fail.
  m_source_id_cache[rid] = full_source_id_set;
  m_record_header_source_id_cache[rid] = rh_sid;
  m_fragment_source_id_cache[rid] = fragment_source_id_set;
  m_source_id_geo_id_cache[rid] = local_source_id_geo_id_map;
  m_source_id_path_cache[rid] = source_id_path_map;
  m_subsystem_source_id_cache[rid] = subsystem_source_id_map;
  m_fragment_type_source_id_cache[rid] = fragment_type_source_id_map;
  m_subdetector_source_id_cache[rid] = subdetector_source_id_map;
}

void
HDF5RawDataFile::throw_if_record_id_not_found(const record_id_t& rid)
{
  if (get_all_record_ids().count(rid) == 0) {
    throw RecordIDNotFound(ERS_HERE, rid.first, rid.second);
  }
}

const std::string&
HDF5RawDataFile::get_cached_source_id_path(const record_id_t& rid, const daqdataformats::SourceID& source_id) const
{
  auto const& path_map = m_source_id_path_cache.at(rid);
  const auto iter = path_map.find(source_id);
  if (iter == path_map.end()) {
    throw SourceIDNotFound(ERS_HERE, source_id.to_string(), rid.first, rid.second);
  }
  return iter->second;
}

/**
 * @brief Return a vector of dataset names
 */
std::vector<std::string>
HDF5RawDataFile::get_dataset_paths(std::string top_level_group_name)
{
  if (top_level_group_name.empty())
    top_level_group_name = m_file_ptr->getPath();

  // Vector containing the path list to the HDF5 datasets
  std::vector<std::string> path_list;

  HighFive::Group parent_group = m_file_ptr->getGroup(top_level_group_name);
  if (!parent_group.isValid())
    throw InvalidHDF5Group(ERS_HERE, top_level_group_name);

  explore_subgroup(parent_group, top_level_group_name, path_list);

  return path_list;
}

/**
 * @brief Return all of the record numbers in the file.
 */
const HDF5RawDataFile::record_id_set& // NOLINT(build/unsigned)
HDF5RawDataFile::get_all_record_ids()
{
  if (!m_all_record_ids_in_file.empty())
    return m_all_record_ids_in_file;

  // records are at the top level

  HighFive::Group parent_group = m_file_ptr->getGroup(m_file_ptr->getPath());

  std::vector<std::string> childNames = parent_group.listObjectNames();
  const std::string record_prefix = m_file_layout_ptr->get_record_name_prefix();
  const size_t record_prefix_size = record_prefix.size();

  for (auto const& name : childNames) {
    auto loc = name.find(record_prefix);

    if (loc == std::string::npos)
      continue;

    auto rec_num_string = name.substr(loc + record_prefix_size);

    loc = rec_num_string.find(".");
    if (loc == std::string::npos) {
      m_all_record_ids_in_file.insert(std::make_pair(std::stoll(rec_num_string), 0));
    } else {
      auto seq_num_string = rec_num_string.substr(loc + 1);
      rec_num_string.resize(loc); // remove anything from '.' onwards
      m_all_record_ids_in_file.insert(std::make_pair(std::stoll(rec_num_string), std::stoi(seq_num_string)));
    }

  } // end loop over childNames

  return m_all_record_ids_in_file;
}

std::set<uint64_t>
HDF5RawDataFile::get_all_record_numbers() // NOLINT(build/unsigned)
{
  ers::warning(DeprecatedUsage(ERS_HERE,
                               "get_all_record_numbers()",
                               "Use get_all_record_ids(), which returns a record_number,sequence_number pair."));

  std::set<uint64_t> record_numbers; // NOLINT(build/unsigned)
  for (auto const& rid : get_all_record_ids())
    record_numbers.insert(rid.first);

  return record_numbers;
}

HDF5RawDataFile::record_id_set
HDF5RawDataFile::get_all_trigger_record_ids()
{
  check_record_type("TriggerRecord");
  return get_all_record_ids();
}

std::set<daqdataformats::trigger_number_t>
HDF5RawDataFile::get_all_trigger_record_numbers()
{
  ers::warning(
    DeprecatedUsage(ERS_HERE,
                    "get_all_trigger_record_numbers()",
                    "Use get_all_trigger_record_ids(), which returns a record_number,sequence_number pair."));

  return get_all_record_numbers();
}

HDF5RawDataFile::record_id_set
HDF5RawDataFile::get_all_timeslice_ids()
{
  check_record_type("TimeSlice");
  return get_all_record_ids();
}

std::set<daqdataformats::timeslice_number_t>
HDF5RawDataFile::get_all_timeslice_numbers()
{
  check_record_type("TimeSlice");
  return get_all_record_numbers();
}

/**
 * @brief Return a vector of dataset names that correspond to record headers
 */
std::vector<std::string>
HDF5RawDataFile::get_record_header_dataset_paths()
{

  std::vector<std::string> rec_paths;

  if (get_version() >= 2) {
    for (auto const& rec_id : get_all_record_ids())
      rec_paths.push_back(get_record_header_dataset_path(rec_id));
  } else {
    for (auto const& path : get_dataset_paths()) {
      if (path.find(m_file_layout_ptr->get_record_header_dataset_name()) != std::string::npos) {
        rec_paths.push_back(path);
      }
    }
  }

  return rec_paths;
}

std::vector<std::string>
HDF5RawDataFile::get_trigger_record_header_dataset_paths()
{
  check_record_type("TriggerRecord");
  return get_record_header_dataset_paths();
}

std::vector<std::string>
HDF5RawDataFile::get_timeslice_header_dataset_paths()
{
  check_record_type("TimeSlice");
  return get_record_header_dataset_paths();
}

std::string
HDF5RawDataFile::get_record_header_dataset_path(const record_id_t& rid)
{
  throw_if_record_id_not_found(rid);

  if (get_version() <= 2) {
    return (m_file_ptr->getPath() + m_file_layout_ptr->get_record_header_path(rid.first, rid.second));
  } else {
    daqdataformats::SourceID source_id = get_record_header_source_id(rid);
    return get_cached_source_id_path(rid, source_id);
  }
}

std::string
HDF5RawDataFile::get_record_header_dataset_path(const uint64_t rec_num, // NOLINT (build/unsigned)
                                                const daqdataformats::sequence_number_t seq_num)
{
  return get_record_header_dataset_path(std::make_pair(rec_num, seq_num));
}

std::string
HDF5RawDataFile::get_trigger_record_header_dataset_path(const record_id_t& rid)
{
  check_record_type("TriggerRecord");
  return get_record_header_dataset_path(rid);
}

std::string
HDF5RawDataFile::get_trigger_record_header_dataset_path(const daqdataformats::trigger_number_t trig_num,
                                                        const daqdataformats::sequence_number_t seq_num)
{
  check_record_type("TriggerRecord");
  return get_record_header_dataset_path(trig_num, seq_num);
}

std::string
HDF5RawDataFile::get_timeslice_header_dataset_path(const record_id_t& rid)
{
  check_record_type("TimeSlice");
  return get_record_header_dataset_path(rid.first, 0);
}

std::string
HDF5RawDataFile::get_timeslice_header_dataset_path(const daqdataformats::timeslice_number_t ts_num)
{
  check_record_type("TimeSlice");
  return get_record_header_dataset_path(ts_num);
}

/**
 * @brief Return a vector of dataset names that correspond to Fragemnts
 * Note: this gets all datsets, and then removes those that look like TriggerRecordHeader ones
 *       one could instead loop through all system types and ask for appropriate datsets in those
 *       however, probably that's more time consuming
 */
std::vector<std::string>
HDF5RawDataFile::get_all_fragment_dataset_paths()
{
  std::vector<std::string> frag_paths;

  for (auto const& path : get_dataset_paths()) {
    if (path.find(m_file_layout_ptr->get_record_header_dataset_name()) == std::string::npos)
      frag_paths.push_back(path);
  }

  return frag_paths;
}

// get all fragment dataset paths for given record ID
std::vector<std::string>
HDF5RawDataFile::get_fragment_dataset_paths(const record_id_t& rid)
{
  throw_if_record_id_not_found(rid);

  std::vector<std::string> frag_paths;
  if (get_version() <= 2) {
    std::string record_group_path =
      m_file_ptr->getPath() + m_file_layout_ptr->get_record_number_string(rid.first, rid.second);

    for (auto const& path : get_dataset_paths(record_group_path)) {
      if (path.find(m_file_layout_ptr->get_record_header_dataset_name()) == std::string::npos)
        frag_paths.push_back(path);
    }
  } else {
    std::set<daqdataformats::SourceID> source_id_list = get_fragment_source_ids(rid);
    for (auto const& source_id : source_id_list) {
      frag_paths.push_back(get_cached_source_id_path(rid, source_id));
    }
  }
  return frag_paths;
}

// get all fragment dataset paths for given record ID
std::vector<std::string>
HDF5RawDataFile::get_fragment_dataset_paths(const uint64_t rec_num, // NOLINT (build/unsigned)
                                            const daqdataformats::sequence_number_t seq_num)
{
  return get_fragment_dataset_paths(std::make_pair(rec_num, seq_num));
}

// get all fragment dataset paths for a Subsystem
std::vector<std::string>
HDF5RawDataFile::get_fragment_dataset_paths(const daqdataformats::SourceID::Subsystem subsystem)
{
  std::vector<std::string> frag_paths;
  for (auto const& rid : get_all_record_ids()) {
    if (get_version() <= 2) {
      auto datasets = get_dataset_paths(m_file_ptr->getPath() +
                                        m_file_layout_ptr->get_fragment_type_path(rid.first, rid.second, subsystem));
      frag_paths.insert(frag_paths.end(), datasets.begin(), datasets.end());
    } else {
      std::set<daqdataformats::SourceID> source_id_list = get_source_ids_for_subsystem(rid, subsystem);
      for (auto const& source_id : source_id_list) {
        frag_paths.push_back(get_cached_source_id_path(rid, source_id));
      }
    }
  }
  return frag_paths;
}

std::vector<std::string>
HDF5RawDataFile::get_fragment_dataset_paths(const std::string& subsystem_name)
{
  daqdataformats::SourceID::Subsystem subsystem = daqdataformats::SourceID::string_to_subsystem(subsystem_name);
  return get_fragment_dataset_paths(subsystem);
}

std::vector<std::string>
HDF5RawDataFile::get_fragment_dataset_paths(const record_id_t& rid, const daqdataformats::SourceID::Subsystem subsystem)
{
  throw_if_record_id_not_found(rid);

  if (get_version() <= 2) {
    return get_dataset_paths(m_file_ptr->getPath() +
                             m_file_layout_ptr->get_fragment_type_path(rid.first, rid.second, subsystem));
  } else {
    std::vector<std::string> frag_paths;
    std::set<daqdataformats::SourceID> source_id_list = get_source_ids_for_subsystem(rid, subsystem);
    for (auto const& source_id : source_id_list) {
      frag_paths.push_back(get_cached_source_id_path(rid, source_id));
    }
    return frag_paths;
  }
}

std::vector<std::string>
HDF5RawDataFile::get_fragment_dataset_paths(const record_id_t& rid, const std::string& subsystem_name)
{
  daqdataformats::SourceID::Subsystem subsystem = daqdataformats::SourceID::string_to_subsystem(subsystem_name);
  return get_fragment_dataset_paths(rid, subsystem);
}

#if 0
// get all fragment dataset paths for a SourceID
std::vector<std::string>
HDF5RawDataFile::get_fragment_dataset_paths(const daqdataformats::SourceID& source_id)
{
  std::vector<std::string> frag_paths;

  for (auto const& rid : get_all_record_ids())
    frag_paths.push_back(m_file_ptr->getPath() +
                         m_file_layout_ptr->get_fragment_path(rid.first, rid.second, source_id));

  return frag_paths;
}

std::vector<std::string>
HDF5RawDataFile::get_fragment_dataset_paths(const daqdataformats::SourceID::Subsystem type,
                                               const uint32_t id) // NOLINT(build/unsigned)
{
  return get_fragment_dataset_paths(daqdataformats::SourceID(type, source_id));
}
std::vector<std::string>
HDF5RawDataFile::get_fragment_dataset_paths(const std::string& typestring,
                                               const uint32_t id) // NOLINT(build/unsigned)
{
  return get_fragment_dataset_paths(
    daqdataformats::SourceID(daqdataformats::SourceID::string_to_subsystem(typestring), source_id));
}

std::set<daqdataformats::SourceID>
HDF5RawDataFile::get_source_ids(std::vector<std::string> const& frag_dataset_paths)
{
  std::set<daqdataformats::SourceID> source_ids;
  std::vector<std::string> path_elements;
  std::string s;
  for (auto const& frag_dataset : frag_dataset_paths) {
    path_elements.clear();
    std::istringstream iss(frag_dataset);
    while (std::getline(iss, s, '/')) {
      if (s.size() > 0)
        path_elements.push_back(s);
    }
    source_ids.insert(m_file_layout_ptr->get_source_id_from_path_elements(path_elements));
  }

  return source_ids;
}
#endif

HDF5SourceIDHandler::source_id_geo_id_map_t
HDF5RawDataFile::get_srcid_geoid_map() const
{

  return m_file_level_source_id_geo_id_map;
}

std::set<uint64_t> // NOLINT(build/unsigned)
HDF5RawDataFile::get_all_geo_ids() const
{
  std::set<uint64_t> set_of_geo_ids;
  // 13-Sep-2022, KAB
  // It would be safer, but slower, to fetch all of the geo_ids from the
  // individual records, and we'll go with faster, for now.  If/when we
  // change the way that we determine the file-level and record-level
  // source_id-to-geo_id maps, we may need to change this code.
  for (auto const& map_entry : m_file_level_source_id_geo_id_map) {
    for (auto const& geo_id : map_entry.second) {
      set_of_geo_ids.insert(geo_id);
    }
  }
  return set_of_geo_ids;
}

std::set<uint64_t> // NOLINT(build/unsigned)
HDF5RawDataFile::get_geo_ids(const record_id_t& rid)
{
  throw_if_record_id_not_found(rid);

  add_record_level_info_to_caches_if_needed(rid);

  std::set<uint64_t> set_of_geo_ids;
  for (auto const& map_entry : m_source_id_geo_id_cache[rid]) {
    for (auto const& geo_id : map_entry.second) {
      set_of_geo_ids.insert(geo_id);
    }
  }
  return set_of_geo_ids;
}

std::set<uint64_t> // NOLINT(build/unsigned)
HDF5RawDataFile::get_geo_ids_for_subdetector(const record_id_t& rid, const detdataformats::DetID::Subdetector subdet)
{
  throw_if_record_id_not_found(rid);

  add_record_level_info_to_caches_if_needed(rid);

  std::set<uint64_t> set_of_geo_ids;
  for (auto const& map_entry : m_source_id_geo_id_cache[rid]) {
    for (auto const& geo_id : map_entry.second) {
      // FIXME: replace with a proper coder/decoder

      uint16_t det_id = 0xffff & geo_id;
      if (det_id == static_cast<uint16_t>(subdet)) {
        set_of_geo_ids.insert(geo_id);
      }
    }
  }
  return set_of_geo_ids;
}

// get all SourceIDs for given record ID
std::set<daqdataformats::SourceID>
HDF5RawDataFile::get_source_ids(const record_id_t& rid)
{
  throw_if_record_id_not_found(rid);

  add_record_level_info_to_caches_if_needed(rid);

  return m_source_id_cache[rid];
}

daqdataformats::SourceID
HDF5RawDataFile::get_record_header_source_id(const record_id_t& rid)
{
  throw_if_record_id_not_found(rid);

  add_record_level_info_to_caches_if_needed(rid);

  return m_record_header_source_id_cache[rid];
}

std::set<daqdataformats::SourceID>
HDF5RawDataFile::get_fragment_source_ids(const record_id_t& rid)
{
  throw_if_record_id_not_found(rid);

  add_record_level_info_to_caches_if_needed(rid);

  return m_fragment_source_id_cache[rid];
}

std::set<daqdataformats::SourceID>
HDF5RawDataFile::get_source_ids_for_subsystem(const record_id_t& rid,
                                              const daqdataformats::SourceID::Subsystem subsystem)
{
  throw_if_record_id_not_found(rid);

  add_record_level_info_to_caches_if_needed(rid);

  return value_or_empty(m_subsystem_source_id_cache[rid], subsystem);
}

std::set<daqdataformats::SourceID>
HDF5RawDataFile::get_source_ids_for_fragment_type(const record_id_t& rid, const daqdataformats::FragmentType frag_type)
{
  throw_if_record_id_not_found(rid);

  add_record_level_info_to_caches_if_needed(rid);

  return value_or_empty(m_fragment_type_source_id_cache[rid], frag_type);
}

std::set<daqdataformats::SourceID>
HDF5RawDataFile::get_source_ids_for_fragtype_and_subdetector(const record_id_t& rid,
                                                             const std::string& frag_type_name,
                                                             const std::string& subdet_name)
{
  daqdataformats::FragmentType frag_type = daqdataformats::string_to_fragment_type(frag_type_name);
  if (frag_type == daqdataformats::FragmentType::kUnknown)
    throw InvalidFragmentTypeString(ERS_HERE, frag_type_name);
  detdataformats::DetID::Subdetector subdet = detdataformats::DetID::string_to_subdetector(subdet_name);
  if (subdet == detdataformats::DetID::Subdetector::kUnknown)
    throw InvalidSubdetectorString(ERS_HERE, subdet_name);

  throw_if_record_id_not_found(rid);

  add_record_level_info_to_caches_if_needed(rid);

  std::set<daqdataformats::SourceID> fragtype_match_sids =
    value_or_empty(m_fragment_type_source_id_cache[rid], frag_type);
  std::set<daqdataformats::SourceID> detid_match_sids = value_or_empty(m_subdetector_source_id_cache[rid], subdet);
  std::set<daqdataformats::SourceID> combined_set_sids;
  for (auto ftsid : fragtype_match_sids) {
    if (detid_match_sids.contains(ftsid)) {
      combined_set_sids.insert(ftsid);
    }
  }
  return combined_set_sids;
}

std::set<daqdataformats::SourceID>
HDF5RawDataFile::get_source_ids_for_subdetector(const record_id_t& rid, const detdataformats::DetID::Subdetector subdet)
{
  throw_if_record_id_not_found(rid);

  add_record_level_info_to_caches_if_needed(rid);

  return value_or_empty(m_subdetector_source_id_cache[rid], subdet);
}

HighFive::DataSet
HDF5RawDataFile::get_valid_dataset(const std::string& dataset_path)
{
  HighFive::Group parent_group = m_file_ptr->getGroup("/");
  HighFive::DataSet data_set = parent_group.getDataSet(dataset_path);

  if (!data_set.isValid())
    throw InvalidHDF5Dataset(ERS_HERE, dataset_path, get_file_name());

  return data_set;
}

std::unique_ptr<char[]>
HDF5RawDataFile::get_dataset_raw_data(const std::string& dataset_path)
{
  HighFive::DataSet data_set = get_valid_dataset(dataset_path);
  const size_t data_size = data_set.getSpace().getElementCount() * sizeof(char);

  auto membuffer = std::make_unique<char[]>(data_size);

  data_set.read(membuffer.get());
  return membuffer;
}

HDF5RawDataFile::malloc_buffer_t
HDF5RawDataFile::get_dataset_raw_data_malloc(const std::string& dataset_path)
{
  HighFive::DataSet data_set = get_valid_dataset(dataset_path);
  const size_t data_size = data_set.getSpace().getElementCount() * sizeof(char);

  // malloc(0) may return nullptr; always allocate at least one byte.
  malloc_buffer_t membuffer(
    static_cast<char*>(std::malloc(data_size > 0 ? data_size : 1))); // NOLINT(cppcoreguidelines-no-malloc)
  if (membuffer == nullptr) {
    throw std::bad_alloc();
  }

  data_set.read(membuffer.get());
  return membuffer;
}

daqdataformats::FragmentHeader
HDF5RawDataFile::get_frag_header(const std::string& dataset_name)
{
  HighFive::DataSet data_set = get_valid_dataset(dataset_name);
  daqdataformats::FragmentHeader header;
  size_t const header_size = sizeof(daqdataformats::FragmentHeader);

  if (get_version() < 8) {
    data_set.select({ 0, 0 }, { header_size, 1 }).read(reinterpret_cast<char*>(&header)); // NOLINT
    return header;
  }

  std::vector<char> const header_bytes = get_attribute<std::vector<char>>(data_set, s_fragment_header_attr_name);
  if (header_bytes.size() != header_size)
    throw InvalidHDF5Attribute(ERS_HERE, s_fragment_header_attr_name);

  std::memcpy(&header, header_bytes.data(), header_size);
  return header;
}

daqdataformats::FragmentHeader
HDF5RawDataFile::get_frag_header(const record_id_t& rid, const daqdataformats::SourceID& source_id)
{
  if (get_version() < 2)
    throw IncompatibleFileLayoutVersion(ERS_HERE, get_version(), 2, MAX_FILELAYOUT_VERSION);

  throw_if_record_id_not_found(rid);

  add_record_level_info_to_caches_if_needed(rid);

  return get_frag_header(get_cached_source_id_path(rid, source_id));
}

std::unique_ptr<daqdataformats::Fragment>
HDF5RawDataFile::get_frag_ptr(const std::string& dataset_name)
{
  if (get_version() < 8) {
    // Fragment frees an adopted buffer with free(), so the buffer must come from malloc.
    auto membuffer = get_dataset_raw_data_malloc(dataset_name);
    auto frag_ptr = std::make_unique<daqdataformats::Fragment>(
      membuffer.release(), dunedaq::daqdataformats::Fragment::BufferAdoptionMode::kTakeOverBuffer);
    return frag_ptr;
  }

  HighFive::DataSet data_set = get_valid_dataset(dataset_name);
  daqdataformats::FragmentHeader const header = get_frag_header(dataset_name);
  size_t const header_size = sizeof(header);
  size_t const data_size = data_set.getSpace().getElementCount();
  if (header.size != header_size + data_size)
    throw FragmentSizeMismatch(ERS_HERE, dataset_name, header.size, header_size + data_size);

  malloc_buffer_t buf(static_cast<char*>(std::malloc(header_size + data_size))); // NOLINT(cppcoreguidelines-no-malloc)
  if (buf == nullptr)
    throw MemoryAllocationFailed(ERS_HERE, dataset_name, header_size + data_size);

  std::memcpy(buf.get(), &header, header_size);
  if (data_size > 0)
    data_set.read(buf.get() + header_size); // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)

  return std::make_unique<daqdataformats::Fragment>(buf.release(),
                                                    daqdataformats::Fragment::BufferAdoptionMode::kTakeOverBuffer);
}

std::unique_ptr<daqdataformats::Fragment>
HDF5RawDataFile::get_frag_ptr(const record_id_t& rid, const daqdataformats::SourceID& source_id)
{
  if (get_version() < 2)
    throw IncompatibleFileLayoutVersion(ERS_HERE, get_version(), 2, MAX_FILELAYOUT_VERSION);

  throw_if_record_id_not_found(rid);

  add_record_level_info_to_caches_if_needed(rid);

  return get_frag_ptr(get_cached_source_id_path(rid, source_id));
}

std::unique_ptr<daqdataformats::Fragment>
HDF5RawDataFile::get_frag_ptr(const uint64_t rec_num, // NOLINT(build/unsigned)
                              const daqdataformats::sequence_number_t seq_num,
                              const daqdataformats::SourceID& source_id)
{
  record_id_t rid = std::make_pair(rec_num, seq_num);
  return get_frag_ptr(rid, source_id);
}

std::unique_ptr<daqdataformats::Fragment>
HDF5RawDataFile::get_frag_ptr(const record_id_t& rid,
                              const daqdataformats::SourceID::Subsystem type,
                              const uint32_t id) // NOLINT(build/unsigned)
{
  daqdataformats::SourceID source_id(type, id);
  return get_frag_ptr(rid, source_id);
}

std::unique_ptr<daqdataformats::Fragment>
HDF5RawDataFile::get_frag_ptr(const uint64_t rec_num, // NOLINT(build/unsigned)
                              const daqdataformats::sequence_number_t seq_num,
                              const daqdataformats::SourceID::Subsystem type,
                              const uint32_t id) // NOLINT(build/unsigned)
{
  record_id_t rid = std::make_pair(rec_num, seq_num);
  daqdataformats::SourceID source_id(type, id);
  return get_frag_ptr(rid, source_id);
}

std::unique_ptr<daqdataformats::Fragment>
HDF5RawDataFile::get_frag_ptr(const record_id_t& rid,
                              const std::string& typestring,
                              const uint32_t id) // NOLINT(build/unsigned)
{
  daqdataformats::SourceID source_id(daqdataformats::SourceID::string_to_subsystem(typestring), id);
  return get_frag_ptr(rid, source_id);
}

std::unique_ptr<daqdataformats::Fragment>
HDF5RawDataFile::get_frag_ptr(const uint64_t rec_num, // NOLINT(build/unsigned)
                              const daqdataformats::sequence_number_t seq_num,
                              const std::string& typestring,
                              const uint32_t id) // NOLINT(build/unsigned)
{
  record_id_t rid = std::make_pair(rec_num, seq_num);
  daqdataformats::SourceID source_id(daqdataformats::SourceID::string_to_subsystem(typestring), id);
  return get_frag_ptr(rid, source_id);
}

std::unique_ptr<daqdataformats::Fragment>
HDF5RawDataFile::get_frag_ptr(const record_id_t& rid,
                              const uint64_t geo_id) // NOLINT(build/unsigned)
{
  daqdataformats::SourceID sid = get_source_id_for_geo_id(rid, geo_id);
  return get_frag_ptr(rid, sid);
}

std::unique_ptr<daqdataformats::Fragment>
HDF5RawDataFile::get_frag_ptr(const uint64_t rec_num, // NOLINT(build/unsigned)
                              const daqdataformats::sequence_number_t seq_num,
                              const uint64_t geo_id) // NOLINT(build/unsigned)
{
  record_id_t rid = std::make_pair(rec_num, seq_num);
  return get_frag_ptr(rid, geo_id);
}

std::unique_ptr<daqdataformats::TriggerRecordHeader>
HDF5RawDataFile::get_trh_ptr(const std::string& dataset_name)
{
  auto membuffer = get_dataset_raw_data(dataset_name);
  // The header copies the buffer, which is then freed by membuffer.
  auto trh_ptr = std::make_unique<daqdataformats::TriggerRecordHeader>(membuffer.get(), true);
  return trh_ptr;
}

std::unique_ptr<daqdataformats::TriggerRecordHeader>
HDF5RawDataFile::get_trh_ptr(const record_id_t& rid)
{
  if (get_version() < 2)
    throw IncompatibleFileLayoutVersion(ERS_HERE, get_version(), 2, MAX_FILELAYOUT_VERSION);

  throw_if_record_id_not_found(rid);

  add_record_level_info_to_caches_if_needed(rid);

  daqdataformats::SourceID rh_source_id = m_record_header_source_id_cache[rid];
  return get_trh_ptr(get_cached_source_id_path(rid, rh_source_id));
}

std::unique_ptr<daqdataformats::TimeSliceHeader>
HDF5RawDataFile::get_tsh_ptr(const std::string& dataset_name)
{
  auto membuffer = get_dataset_raw_data(dataset_name);
  auto tsh_ptr = std::make_unique<daqdataformats::TimeSliceHeader>(
    *(reinterpret_cast<daqdataformats::TimeSliceHeader*>(membuffer.get()))); // NOLINT
  return tsh_ptr;
}

std::unique_ptr<daqdataformats::TimeSliceHeader>
HDF5RawDataFile::get_tsh_ptr(const record_id_t& rid)
{
  if (get_version() < 2)
    throw IncompatibleFileLayoutVersion(ERS_HERE, get_version(), 2, MAX_FILELAYOUT_VERSION);

  throw_if_record_id_not_found(rid);

  add_record_level_info_to_caches_if_needed(rid);

  daqdataformats::SourceID rh_source_id = m_record_header_source_id_cache[rid];
  return get_tsh_ptr(get_cached_source_id_path(rid, rh_source_id));
}

daqdataformats::TriggerRecord
HDF5RawDataFile::get_trigger_record(const record_id_t& rid)
{
  daqdataformats::TriggerRecord trigger_record(*get_trh_ptr(rid));
  for (auto const& frag_path : get_fragment_dataset_paths(rid)) {
    trigger_record.add_fragment(get_frag_ptr(frag_path));
  }

  return trigger_record;
}

daqdataformats::TimeSlice
HDF5RawDataFile::get_timeslice(const daqdataformats::timeslice_number_t ts_num)
{
  daqdataformats::TimeSlice timeslice(*get_tsh_ptr(ts_num));
  for (auto const& frag_path : get_fragment_dataset_paths(ts_num)) {
    timeslice.add_fragment(get_frag_ptr(frag_path));
  }

  return timeslice;
}

std::vector<uint64_t> // NOLINT(build/unsigned)
HDF5RawDataFile::get_geo_ids_for_source_id(const record_id_t& rid, const daqdataformats::SourceID& source_id)
{
  throw_if_record_id_not_found(rid);

  add_record_level_info_to_caches_if_needed(rid);

  return value_or_empty(m_source_id_geo_id_cache[rid], source_id);
}

daqdataformats::SourceID
HDF5RawDataFile::get_source_id_for_geo_id(const record_id_t& rid,
                                          const uint64_t requested_geo_id) // NOLINT(build/unsigned)
{
  throw_if_record_id_not_found(rid);

  add_record_level_info_to_caches_if_needed(rid);

  // if we want to make this faster, we could build a reverse lookup cache in
  // add_record_level_info_to_caches_if_needed() and just look up the requested geo_id here
  for (auto const& map_entry : m_source_id_geo_id_cache[rid]) {
    auto geoid_list = map_entry.second;
    for (auto const& geoid_from_list : geoid_list) {
      if (geoid_from_list == requested_geo_id) {
        return map_entry.first;
      }
    }
  }

  daqdataformats::SourceID empty_sid;
  return empty_sid;
}

} // namespace hdf5libs
} // namespace dunedaq
