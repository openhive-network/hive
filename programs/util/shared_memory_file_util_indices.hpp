#pragma once

#include <chainbase/chainbase.hpp>

#include <hive/chain/util/decoded_types_data_storage.hpp>
#include <hive/chain/util/type_registrar.hpp>

#include <boost/core/demangle.hpp>

#include <functional>
#include <optional>
#include <string>
#include <typeinfo>

// The indices this tool can find in a shared memory file, added in groups that are defined in separate translation
// units: adding an index instantiates chainbase's generic_index for it, and doing that for all of them in one unit
// takes about 10 minutes and 12 GB to compile.
namespace shared_memory_file_util
{
  // verify if index is in DB and log that info.
  // If index is not "added" to DB, we will not get data about it, so we need to add all indices first to check which indices are in shared memory file.
  template <typename T>
  std::optional<std::string> add_index_to_db(chainbase::database &db, hive::chain::util::decoded_types_data_storage &read_types)
  {
    try
    {
      db.add_index<T>();
      hive::chain::util::type_registrar<T> registrar;
      static_cast<hive::chain::util::abstract_type_registrar&>(registrar).register_type(read_types);
      const std::string index_name = boost::core::demangle(typeid(T).name());
      // ilog("Index: ${index} is in the shared memory file", ("index", index_name));
      return index_name;
    }
    catch (const chainbase::container_layout_mismatch&)
    {
      // the index is stored, but this build cannot read it
      throw;
    }
    catch (std::logic_error &e)
    {
      // dlog("Adding ${index} to DB failed", ("index", boost::core::demangle(typeid(T).name())));
    }

    return std::optional<std::string>();
  }

  // Receives the result of add_index_to_db for each index of a group, in the group's order.
  using index_name_saver = std::function<void(std::optional<std::string>)>;

  // The groups, in the order the indices are listed.
  void add_account_indices(chainbase::database &db, hive::chain::util::decoded_types_data_storage &read_types, const index_name_saver &save);
  void add_comment_indices(chainbase::database &db, hive::chain::util::decoded_types_data_storage &read_types, const index_name_saver &save);
  void add_global_and_market_indices(chainbase::database &db, hive::chain::util::decoded_types_data_storage &read_types, const index_name_saver &save);
  void add_vesting_and_transfer_indices(chainbase::database &db, hive::chain::util::decoded_types_data_storage &read_types, const index_name_saver &save);
  void add_transaction_and_witness_indices(chainbase::database &db, hive::chain::util::decoded_types_data_storage &read_types, const index_name_saver &save);
  void add_rc_and_volatile_indices(chainbase::database &db, hive::chain::util::decoded_types_data_storage &read_types, const index_name_saver &save);
  void add_plugin_indices(chainbase::database &db, hive::chain::util::decoded_types_data_storage &read_types, const index_name_saver &save);

  std::optional<std::string> add_dynamic_global_property_index(chainbase::database &db, hive::chain::util::decoded_types_data_storage &read_types);
}
