/*
  * Copyright (c) 2020-2026 Hive blockchain community contributors.
  * Hive is a decentralized, open-source blockchain project maintained by its community.
  *
  * Copyright (c) 2015 Cryptonomex, Inc., and contributors.
  *
  * The MIT License
  *
  * Permission is hereby granted, free of charge, to any person obtaining a copy
  * of this software and associated documentation files (the "Software"), to deal
  * in the Software without restriction, including without limitation the rights
  * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
  * copies of the Software, and to permit persons to whom the Software is
  * furnished to do so, subject to the following conditions:
  *
  * The above copyright notice and this permission notice shall be included in
  * all copies or substantial portions of the Software.
  *
  * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
  * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
  * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
  * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
  * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
  * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
  * THE SOFTWARE.
  */
#ifdef IS_TEST_NET
#include <boost/test/unit_test.hpp>

#include <hive/chain/hive_fwd.hpp>

#include <hive/chain/detail/state/convert_request_object.hpp>
#include <hive/chain/detail/state/collateralized_convert_request_object.hpp>
#include <hive/chain/detail/state/escrow_object.hpp>
#include <hive/chain/detail/state/savings_withdraw_object.hpp>
#include <hive/chain/detail/state/liquidity_reward_balance_object.hpp>
#include <hive/chain/detail/state/feed_history_object.hpp>
#include <hive/chain/detail/state/limit_order_object.hpp>
#include <hive/chain/detail/state/withdraw_vesting_route_object.hpp>
#include <hive/chain/detail/state/decline_voting_rights_request_object.hpp>
#include <hive/chain/detail/state/reward_fund_object.hpp>
#include <hive/chain/detail/state/recurrent_transfer_object.hpp>
#include <hive/chain/database.hpp>
#include <hive/chain/detail/state/comment_object.hpp>
#include <hive/chain/detail/state/witness_objects.hpp>
#include <hive/chain/detail/state/hardfork_property_object.hpp>
#include <hive/chain/detail/state/global_property_object.hpp>
// Multiindex headers for index type definitions
#include <hive/chain/detail/state/comment_object_multiindex.hpp>
#include <hive/chain/detail/state/transaction_object_multiindex.hpp>
#include <hive/chain/detail/state/dhf_objects_multiindex.hpp>
#include <hive/chain/detail/state/block_summary_object_multiindex.hpp>
#include <hive/chain/detail/state/hardfork_property_object_multiindex.hpp>
#include <hive/chain/detail/state/witness_objects_multiindex.hpp>
#include <hive/chain/detail/state/global_property_object_multiindex.hpp>
#include <hive/chain/detail/state/feed_history_object_multiindex.hpp>
#include <hive/chain/detail/state/limit_order_object_multiindex.hpp>
#include <hive/chain/detail/state/decline_voting_rights_request_object_multiindex.hpp>
#include <hive/chain/detail/state/reward_fund_object_multiindex.hpp>
#include <hive/chain/detail/state/recurrent_transfer_object_multiindex.hpp>
#include <hive/chain/detail/state/convert_request_object_multiindex.hpp>
#include <hive/chain/detail/state/collateralized_convert_request_object_multiindex.hpp>
#include <hive/chain/detail/state/escrow_object_multiindex.hpp>
#include <hive/chain/detail/state/savings_withdraw_object_multiindex.hpp>
#include <hive/chain/detail/state/liquidity_reward_balance_object_multiindex.hpp>
#include <hive/chain/detail/state/withdraw_vesting_route_object_multiindex.hpp>

#include <hive/protocol/asset.hpp>
#include <hive/plugins/condenser_api/condenser_api_legacy_objects.hpp>

#include <fc/crypto/digest.hpp>
#include <fc/crypto/elliptic.hpp>
#include <fc/reflect/variant.hpp>

#include "../db_fixture/clean_database_fixture.hpp"

#include <cmath>

using namespace hive;
using namespace hive::chain;
using namespace hive::protocol;


BOOST_FIXTURE_TEST_SUITE( serialization_tests, clean_database_fixture )

BOOST_AUTO_TEST_CASE( serialization_raw_test )
{
  try {
    ACTORS( DEFAULT_VESTING, (alice)(bob) );
    transfer_operation op;
    op.from = "alice";
    op.to = "bob";
    op.amount = asset(100,HIVE_SYMBOL);

    signed_transaction trx;
    trx.operations.push_back( op );
    auto packed = fc::raw::pack_to_vector( trx );
    full_transaction_ptr unpacked = full_transaction_type::create_from_serialized_transaction( packed.data(), packed.size(), false/*use_transaction_cache*/);
    unpacked->get_transaction().validate();

    full_transaction_ptr _trx = hive::chain::full_transaction_type::create_from_signed_transaction( trx, hive::protocol::pack_type::legacy, false /* cache this transaction */);

    BOOST_CHECK( _trx->get_digest() == unpacked->get_digest() );
  } catch (fc::exception& e) {
    edump((e.to_detail_string()));
    throw;
  }
}

BOOST_AUTO_TEST_CASE( serialization_json_test )
{
  try {
    ACTORS( DEFAULT_VESTING, (alice)(bob) );
    transfer_operation op;
    op.from = "alice";
    op.to = "bob";
    op.amount = asset(100,HIVE_SYMBOL);

    fc::variant test(op.amount);
    auto tmp = test.as<asset>();
    BOOST_REQUIRE_EQUAL( tmp, op.amount );

    signed_transaction trx;
    trx.operations.push_back( op );
    fc::variant packed(trx);

    const full_transaction_ptr unpacked = hive::chain::full_transaction_type::create_from_signed_transaction( packed.as<signed_transaction>(), hive::protocol::pack_type::legacy, false /* cache this transaction */);
    const full_transaction_ptr _trx = hive::chain::full_transaction_type::create_from_signed_transaction( trx, hive::protocol::pack_type::legacy, false /* cache this transaction */) ;

    unpacked->get_transaction().validate();
    BOOST_CHECK( _trx->get_digest() == unpacked->get_digest() );
  } catch (fc::exception& e) {
    edump((e.to_detail_string()));
    throw;
  }
}

BOOST_AUTO_TEST_CASE( legacy_asset_test )
{
  try
  {
    using hive::protocol::legacy_asset;

    BOOST_CHECK_EQUAL( legacy_asset().symbol.decimals(), 3 );
    BOOST_CHECK_EQUAL( legacy_asset().to_string(), "0.000 TESTS" );

    BOOST_TEST_MESSAGE( "Asset Test" );
    legacy_asset hive = legacy_asset::from_string( "123.456 TESTS" );
    legacy_asset hbd = legacy_asset::from_string( "654.321 TBD" );
    legacy_asset tmp = legacy_asset::from_string( "0.456 TESTS" );
    BOOST_CHECK_EQUAL( tmp.amount.value, 456 );
    tmp = legacy_asset::from_string( "0.056 TESTS" );
    BOOST_CHECK_EQUAL( tmp.amount.value, 56 );

    BOOST_CHECK_EQUAL( hive.amount.value, 123456 );
    BOOST_CHECK_EQUAL( hive.symbol.decimals(), 3 );
    BOOST_CHECK_EQUAL( hive.to_string(), "123.456 TESTS" );
    BOOST_CHECK( hive.symbol == HIVE_SYMBOL );
    BOOST_CHECK_EQUAL( legacy_asset::from_asset( asset( 50, HIVE_SYMBOL ) ).to_string(), "0.050 TESTS" );
    BOOST_CHECK_EQUAL( legacy_asset::from_asset( asset(50000, HIVE_SYMBOL ) ) .to_string(), "50.000 TESTS" );

    BOOST_CHECK_EQUAL( hbd.amount.value, 654321 );
    BOOST_CHECK_EQUAL( hbd.symbol.decimals(), 3 );
    BOOST_CHECK_EQUAL( hbd.to_string(), "654.321 TBD" );
    BOOST_CHECK( hbd.symbol == HBD_SYMBOL );
    BOOST_CHECK_EQUAL( legacy_asset::from_asset( asset(50, HBD_SYMBOL ) ).to_string(), "0.050 TBD" );
    BOOST_CHECK_EQUAL( legacy_asset::from_asset( asset(50000, HBD_SYMBOL ) ).to_string(), "50.000 TBD" );

    BOOST_CHECK_THROW( legacy_asset::from_string( "1.00000000000000000000 TESTS" ), fc::exception );
    BOOST_CHECK_THROW( legacy_asset::from_string( "1.000TESTS" ), fc::exception );
    BOOST_CHECK_THROW( legacy_asset::from_string( "1. 333 TESTS" ), fc::exception ); // Fails because symbol is '333 TESTS', which is too long
    BOOST_CHECK_THROW( legacy_asset::from_string( "1 .333 TESTS" ), fc::exception );
    BOOST_CHECK_THROW( legacy_asset::from_string( "1. 333 X" ), fc::exception ); // Not a system asset
    BOOST_CHECK_THROW( legacy_asset::from_string( "1 .333 X" ), fc::exception );
    BOOST_CHECK_THROW( legacy_asset::from_string( "1 .333" ), fc::exception );
    BOOST_CHECK_THROW( legacy_asset::from_string( "1 1.1" ), fc::exception );
    BOOST_CHECK_THROW( legacy_asset::from_string( "11111111111111111111111111111111111111111111111 TESTS" ), fc::exception );
    BOOST_CHECK_THROW( legacy_asset::from_string( "1.1.1 TESTS" ), fc::exception );
    BOOST_CHECK_THROW( legacy_asset::from_string( "1.abc TESTS" ), fc::exception );
    BOOST_CHECK_THROW( legacy_asset::from_string( " TESTS" ), fc::exception );
    BOOST_CHECK_THROW( legacy_asset::from_string( "TESTS" ), fc::exception );
    BOOST_CHECK_THROW( legacy_asset::from_string( "1.333" ), fc::exception );
    BOOST_CHECK_THROW( legacy_asset::from_string( "1.333 " ), fc::exception );
    BOOST_CHECK_THROW( legacy_asset::from_string( "" ), fc::exception );
    BOOST_CHECK_THROW( legacy_asset::from_string( " " ), fc::exception );
    BOOST_CHECK_THROW( legacy_asset::from_string( "  " ), fc::exception );
    BOOST_CHECK_THROW( legacy_asset::from_string( "100 TESTS" ), fc::exception ); // Does not match system asset precision
  }
  FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE( asset_test )
{
  try
  {
    fc::string s;

    BOOST_CHECK_EQUAL( asset().symbol.decimals(), 3 );
    BOOST_CHECK_EQUAL( fc::json::to_string( asset() ), "{\"amount\":\"0\",\"precision\":3,\"nai\":\"@@000000021\"}" );

    asset hive =  fc::json::from_string( "{\"amount\":\"123456\",    \"precision\":3, \"nai\":\"@@000000021\"}", fc::json::format_validation_mode::full ).as< asset >();
    asset hbd =   fc::json::from_string( "{\"amount\":\"654321\",    \"precision\":3, \"nai\":\"@@000000013\"}", fc::json::format_validation_mode::full ).as< asset >();
    asset vests = fc::json::from_string( "{\"amount\":\"123456789\", \"precision\":6, \"nai\":\"@@000000037\"}", fc::json::format_validation_mode::full ).as< asset >();
    asset tmp =   fc::json::from_string( "{\"amount\":\"456\",       \"precision\":3, \"nai\":\"@@000000021\"}", fc::json::format_validation_mode::full ).as< asset >();
    BOOST_CHECK_EQUAL( tmp.amount.value, 456 );
    tmp = fc::json::from_string( "{\"amount\":\"56\", \"precision\":3, \"nai\":\"@@000000021\"}", fc::json::format_validation_mode::full ).as< asset >();
    BOOST_CHECK_EQUAL( tmp.amount.value, 56 );

    BOOST_CHECK_EQUAL( hive.amount.value, 123456 );
    BOOST_CHECK_EQUAL( hive.symbol.decimals(), 3 );
    BOOST_CHECK_EQUAL( fc::json::to_string( hive ), "{\"amount\":\"123456\",\"precision\":3,\"nai\":\"@@000000021\"}" );
    BOOST_CHECK_EQUAL( hive.symbol.asset_num, HIVE_ASSET_NUM_HIVE );
    BOOST_CHECK_EQUAL( fc::json::to_string( asset( 50, HIVE_SYMBOL ) ), "{\"amount\":\"50\",\"precision\":3,\"nai\":\"@@000000021\"}" );
    BOOST_CHECK_EQUAL( fc::json::to_string( asset( 50000, HIVE_SYMBOL ) ), "{\"amount\":\"50000\",\"precision\":3,\"nai\":\"@@000000021\"}" );

    BOOST_CHECK_EQUAL( hbd.amount.value, 654321 );
    BOOST_CHECK_EQUAL( hbd.symbol.decimals(), 3 );
    BOOST_CHECK_EQUAL( fc::json::to_string( hbd ), "{\"amount\":\"654321\",\"precision\":3,\"nai\":\"@@000000013\"}" );
    BOOST_CHECK_EQUAL( hbd.symbol.asset_num, HIVE_ASSET_NUM_HBD );
    BOOST_CHECK_EQUAL( fc::json::to_string( asset( 50, HBD_SYMBOL ) ), "{\"amount\":\"50\",\"precision\":3,\"nai\":\"@@000000013\"}" );
    BOOST_CHECK_EQUAL( fc::json::to_string( asset( 50000, HBD_SYMBOL ) ), "{\"amount\":\"50000\",\"precision\":3,\"nai\":\"@@000000013\"}" );

    BOOST_CHECK_EQUAL( vests.amount.value, 123456789 );
    BOOST_CHECK_EQUAL( vests.symbol.decimals(), 6 );
    BOOST_CHECK_EQUAL( fc::json::to_string( vests ), "{\"amount\":\"123456789\",\"precision\":6,\"nai\":\"@@000000037\"}" );
    BOOST_CHECK_EQUAL( vests.symbol.asset_num, HIVE_ASSET_NUM_VESTS );
    BOOST_CHECK_EQUAL( fc::json::to_string( asset( 50, VESTS_SYMBOL ) ), "{\"amount\":\"50\",\"precision\":6,\"nai\":\"@@000000037\"}" );
    BOOST_CHECK_EQUAL( fc::json::to_string( asset( 50000, VESTS_SYMBOL ) ), "{\"amount\":\"50000\",\"precision\":6,\"nai\":\"@@000000037\"}" );

    // amount overflow
    BOOST_CHECK_THROW( fc::json::from_string( "{\"amount\":\"9223372036854775808\",\"precision\":3,\"nai\":\"@@000000021\"}", fc::json::format_validation_mode::full ).as< asset >(), fc::exception );

    // precision overflow
    BOOST_CHECK_THROW( fc::json::from_string( "{\"amount\":\"10\",\"precision\":256,\"nai\":\"@@000000021\"}", fc::json::format_validation_mode::full ).as< asset >(), fc::exception );
    // precision underflow
    BOOST_CHECK_THROW( fc::json::from_string( "{\"amount\":\"10\",\"precision\":-1,\"nai\":\"@@000000021\"}", fc::json::format_validation_mode::full ).as< asset >(), fc::exception );

    // Check wrong size tuple
    BOOST_CHECK_THROW( fc::json::from_string( "{\"amount\":\"0\",3]", fc::json::format_validation_mode::full ).as< asset >(), fc::exception );
    BOOST_CHECK_THROW( fc::json::from_string( "{\"amount\":\"0\",\"precision\":3,\"nai\":\"@@000000021\",1}", fc::json::format_validation_mode::full ).as< asset >(), fc::exception );

    // Check non-numeric characters in amount
    BOOST_CHECK_THROW( fc::json::from_string( "{\"amount\":\"foobar\",\"precision\":3,\"nai\":\"@@000000021\"}", fc::json::format_validation_mode::full ).as< asset >(), fc::exception );
    BOOST_CHECK_THROW( fc::json::from_string( "{\"amount\":\"10a\",\"precision\":3,\"nai\":\"@@000000021\"}", fc::json::format_validation_mode::full ).as< asset >(), fc::exception );
    BOOST_CHECK_THROW( fc::json::from_string( "{\"amount\":\"10a00\",\"precision\":3,\"nai\":\"@@000000021\"}", fc::json::format_validation_mode::full ).as< asset >(), fc::exception );

    // Check hex value
    BOOST_CHECK_THROW( fc::json::from_string( "{\"amount\":\"0x8000\",\"precision\":3,\"nai\":\"@@000000021\"}", fc::json::format_validation_mode::full ).as< asset >(), fc::exception );

    // Check octal value
    BOOST_CHECK_EQUAL( fc::json::from_string( "{\"amount\":\"08000\",\"precision\":3,\"nai\":\"@@000000021\"}", fc::json::format_validation_mode::full ).as< asset >().amount.value, 8000 );
  }
  FC_LOG_AND_RETHROW()
}

template< typename T >
std::string hex_bytes( const T& obj )
{
  std::vector<char> data = fc::raw::pack_to_vector( obj );
  std::ostringstream ss;
  static const char hexdigits[] = "0123456789abcdef";

  for( char c : data )
  {
    ss << hexdigits[((c >> 4) & 0x0F)] << hexdigits[c & 0x0F] << ' ';
  }
  return ss.str();
}

void old_pack_symbol(vector<char>& v, asset_symbol_type sym)
{
  if( sym == HIVE_SYMBOL )
  {
    v.push_back('\x03'); v.push_back('T' ); v.push_back('E' ); v.push_back('S' );
    v.push_back('T'   ); v.push_back('S' ); v.push_back('\0'); v.push_back('\0');
    // 03 54 45 53 54 53 00 00
  }
  else if( sym == HBD_SYMBOL )
  {
    v.push_back('\x03'); v.push_back('T' ); v.push_back('B' ); v.push_back('D' );
    v.push_back('\0'  ); v.push_back('\0'); v.push_back('\0'); v.push_back('\0');
    // 03 54 42 44 00 00 00 00
  }
  else if( sym == VESTS_SYMBOL )
  {
    v.push_back('\x06'); v.push_back('V' ); v.push_back('E' ); v.push_back('S' );
    v.push_back('T'   ); v.push_back('S' ); v.push_back('\0'); v.push_back('\0');
    // 06 56 45 53 54 53 00 00
  }
  else
  {
    FC_ASSERT( false, "This method cannot serialize this symbol" );
  }
  return;
}

void old_pack_asset( vector<char>& v, const asset& a )
{
  uint64_t x = uint64_t( a.amount.value );
  v.push_back( char( x & 0xFF ) );   x >>= 8;
  v.push_back( char( x & 0xFF ) );   x >>= 8;
  v.push_back( char( x & 0xFF ) );   x >>= 8;
  v.push_back( char( x & 0xFF ) );   x >>= 8;
  v.push_back( char( x & 0xFF ) );   x >>= 8;
  v.push_back( char( x & 0xFF ) );   x >>= 8;
  v.push_back( char( x & 0xFF ) );   x >>= 8;
  v.push_back( char( x & 0xFF ) );
  old_pack_symbol( v, a.symbol );
  return;
}

std::string old_json_asset( const asset& a )
{
  size_t decimal_places = 0;
  if( (a.symbol == HIVE_SYMBOL) || (a.symbol == HBD_SYMBOL) )
    decimal_places = 3;
  else if( a.symbol == VESTS_SYMBOL )
    decimal_places = 6;
  std::ostringstream ss;
  ss << std::setfill('0') << std::setw(decimal_places+1) << a.amount.value;
  std::string result = ss.str();
  result.insert( result.length() - decimal_places, 1, '.' );
  if( a.symbol == HIVE_SYMBOL )
    result += " TESTS";
  else if( a.symbol == HBD_SYMBOL )
    result += " TBD";
  else if( a.symbol == VESTS_SYMBOL )
    result += " VESTS";
  result.insert(0, 1, '"');
  result += '"';
  return result;
}

BOOST_AUTO_TEST_CASE( asset_raw_test )
{
  try
  {
    BOOST_CHECK( HBD_SYMBOL < HIVE_SYMBOL );
    BOOST_CHECK( HIVE_SYMBOL < VESTS_SYMBOL );

    // get a bunch of random bits
    fc::sha256 h = fc::sha256::hash("");

    std::vector< share_type > amounts;

    for( int i=0; i<64; i++ )
    {
      uint64_t s = (uint64_t(1) << i);
      uint64_t x = (h._hash[0] & (s-1)) | s;
      if( x >= HIVE_MAX_SHARE_SUPPLY )
        break;
      amounts.push_back( share_type( x ) );
    }
    // ilog( "h0:${h0}", ("h0", h._hash[0]) );

    std::vector< asset_symbol_type > symbols;

    symbols.push_back( HIVE_SYMBOL );
    symbols.push_back( HBD_SYMBOL   );
    symbols.push_back( VESTS_SYMBOL );

    for( const share_type& amount : amounts )
    {
      for( const asset_symbol_type& symbol : symbols )
      {
        // check raw::pack() works
        asset a = asset( amount, symbol );
        vector<char> v_old;
        old_pack_asset( v_old, a );
        vector<char> v_cur = fc::raw::pack_to_vector(a);
        // ilog( "${a} : ${d}", ("a", a)("d", hex_bytes( v_old )) );
        // ilog( "${a} : ${d}", ("a", a)("d", hex_bytes( v_cur )) );
        BOOST_CHECK( v_cur == v_old );

        // check raw::unpack() works
        std::istringstream ss( string(v_cur.begin(), v_cur.end()) );
        asset a2;
        fc::raw::unpack( ss, a2 );
        BOOST_CHECK_EQUAL( a, a2 );

        // check conversion to JSON works
        //std::string json_old = old_json_asset(a);
        //std::string json_cur = fc::json::to_string(a);
        // ilog( "json_old: ${j}", ("j", json_old) );
        // ilog( "json_cur: ${j}", ("j", json_cur) );
        //BOOST_CHECK( json_cur == json_old );

        // check JSON serialization is symmetric
        std::string json_cur = fc::json::to_string(a);
        a2 = fc::json::from_string(json_cur, fc::json::format_validation_mode::full).as< asset >();
        BOOST_CHECK_EQUAL( a, a2 );
      }
    }
  }
  FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE( json_tests )
{
  try {
  auto var = fc::json::variants_from_string( "10.6 " );
  var = fc::json::variants_from_string( "10.5" );
  } catch ( const fc::exception& e )
  {
    edump((e.to_detail_string()));
    throw;
  }
}

BOOST_AUTO_TEST_CASE( extended_private_key_type_test )
{
  try
  {
    fc::ecc::extended_private_key key = fc::ecc::extended_private_key( fc::ecc::private_key::generate(),
                                                fc::sha256(),
                                                0, 0, 0 );
    extended_private_key_type type = extended_private_key_type( key );
    std::string packed = std::string( type );
    extended_private_key_type unpacked = extended_private_key_type( packed );
    BOOST_CHECK( type == unpacked );
  } catch ( const fc::exception& e )
  {
    edump((e.to_detail_string()));
    throw;
  }
}

BOOST_AUTO_TEST_CASE( extended_public_key_type_test )
{
  try
  {
    fc::ecc::extended_public_key key = fc::ecc::extended_public_key( fc::ecc::private_key::generate().get_public_key(),
                                                fc::sha256(),
                                                0, 0, 0 );
    extended_public_key_type type = extended_public_key_type( key );
    std::string packed = std::string( type );
    extended_public_key_type unpacked = extended_public_key_type( packed );
    BOOST_CHECK( type == unpacked );
  } catch ( const fc::exception& e )
  {
    edump((e.to_detail_string()));
    throw;
  }
}

BOOST_AUTO_TEST_CASE( version_test )
{
  try
  {
    BOOST_REQUIRE_EQUAL( string( version( 1, 2, 3) ), "1.2.3" );

    fc::variant ver_str( "3.0.0" );
    version ver;
    fc::from_variant( ver_str, ver );
    BOOST_REQUIRE( ver == version( 3, 0 , 0 ) );

    ver_str = fc::variant( "0.0.0" );
    fc::from_variant( ver_str, ver );
    BOOST_REQUIRE( ver == version() );

    ver_str = fc::variant( "1.0.1" );
    fc::from_variant( ver_str, ver );
    BOOST_REQUIRE( ver == version( 1, 0, 1 ) );

    ver_str = fc::variant( "1_0_1" );
    fc::from_variant( ver_str, ver );
    BOOST_REQUIRE( ver == version( 1, 0, 1 ) );

    ver_str = fc::variant( "12.34.56" );
    fc::from_variant( ver_str, ver );
    BOOST_REQUIRE( ver == version( 12, 34, 56 ) );

    // a two-digit revision sorts above a one-digit one and survives the string round trip
    BOOST_REQUIRE( version( 1, 28, 10 ) > version( 1, 28, 9 ) );
    BOOST_REQUIRE( version( 1, 28, 10 ) >= version( 1, 28, 9 ) );
    BOOST_REQUIRE( version( 1, 28, 10 ) < version( 1, 29, 0 ) );
    BOOST_REQUIRE_EQUAL( version( 1, 28, 10 ).rev_v(), 10u );
    BOOST_REQUIRE_EQUAL( string( version( 1, 28, 10 ) ), "1.28.10" );
    fc::variant round_trip;
    fc::to_variant( version( 1, 28, 10 ), round_trip );
    fc::from_variant( round_trip, ver );
    BOOST_REQUIRE( ver == version( 1, 28, 10 ) );
    BOOST_REQUIRE_EQUAL( ver.v_num, version( 1, 28, 10 ).v_num );

    ver_str = fc::variant( "256.0.0" );
    HIVE_REQUIRE_THROW( fc::from_variant( ver_str, ver ), fc::exception );

    ver_str = fc::variant( "0.256.0" );
    HIVE_REQUIRE_THROW( fc::from_variant( ver_str, ver ), fc::exception );

    ver_str = fc::variant( "0.0.65536" );
    HIVE_REQUIRE_THROW( fc::from_variant( ver_str, ver ), fc::exception );

    ver_str = fc::variant( "1.0" );
    HIVE_REQUIRE_THROW( fc::from_variant( ver_str, ver ), fc::exception );

    ver_str = fc::variant( "1.0.0.1" );
    HIVE_REQUIRE_THROW( fc::from_variant( ver_str, ver ), fc::exception );
  }
  FC_LOG_AND_RETHROW();
}

namespace
{
  template< typename... Ts >
  void test_static_variant_same( const fc::static_variant< Ts... >& sv1, const fc::static_variant< Ts... >& sv2 )
  {
    // Check static_variant index (do not waste time on hashing if variants are already holding different data)
    BOOST_REQUIRE_EQUAL( sv1.which(), sv2.which() );

    // Check if comment_options_extension hashes match
    BOOST_REQUIRE( fc::sha256::hash( sv1 ) == fc::sha256::hash( sv2 ) );
  }

  template< typename T >
  T serialize_with_legacy( const std::string& data, hive::protocol::transaction_serialization_type transaction_serialization )
  {
    try
    {
      serialization_mode_controller::mode_guard guard( transaction_serialization );
      T result = fc::json::from_string( data, fc::json::format_validation_mode::full ).as < T >();
      return result;
    } FC_LOG_AND_RETHROW();
  }
}

BOOST_AUTO_TEST_CASE( comment_options_extension_test )
{
  try
  {
    comment_options_extension coe_legacy, coe_new;

    BOOST_CHECK_NO_THROW(
      coe_legacy = serialize_with_legacy< comment_options_extension >(
        "[0,{\"beneficiaries\":[{\"account\":\"alice\",\"weight\":10000}]}]", // condenser_api output
        hive::protocol::transaction_serialization_type::legacy
      );
    );

    BOOST_CHECK_NO_THROW(
      coe_new = serialize_with_legacy< comment_options_extension >(
        "{\"type\":\"comment_payout_beneficiaries\",\"value\":{\"beneficiaries\":[{\"account\":\"alice\",\"weight\":10000}]}}", // block_api output
        hive::protocol::transaction_serialization_type::hf26
      );
    );

    test_static_variant_same( coe_legacy, coe_new );
  }
  FC_LOG_AND_RETHROW();
}

BOOST_AUTO_TEST_CASE( recurrent_transfer_extension_test )
{
  try
  {
    recurrent_transfer_extension rte_legacy, rte_legacy_object, rte_new;

    BOOST_CHECK_NO_THROW(
      rte_legacy = serialize_with_legacy< recurrent_transfer_extension >(
        "[1,{\"pair_id\":3}]", // condenser_api output
        hive::protocol::transaction_serialization_type::legacy
      );
    );

    BOOST_CHECK_NO_THROW(
      rte_legacy_object = serialize_with_legacy< recurrent_transfer_extension >(
        "{\"type\":1,\"value\":{\"pair_id\":3}}", // accepted by condenser_api.broadcast_transaction
        hive::protocol::transaction_serialization_type::legacy
      );
    );

    BOOST_CHECK_NO_THROW(
      rte_new = serialize_with_legacy< recurrent_transfer_extension >(
        "{\"type\":\"recurrent_transfer_pair_id\",\"value\":{\"pair_id\":3}}", // block_api output
        hive::protocol::transaction_serialization_type::hf26
      );
    );

    BOOST_REQUIRE_EQUAL( rte_new.get< recurrent_transfer_pair_id >().pair_id, 3 );
    test_static_variant_same( rte_legacy, rte_new );
    test_static_variant_same( rte_legacy_object, rte_new );

    // An operation emitted in legacy format must be accepted back in legacy format
    recurrent_transfer_operation op;
    op.from = "alice";
    op.to = "bob";
    op.amount = ASSET( "0.002 TESTS" );
    op.memo = "test";
    op.recurrence = 24;
    op.executions = 2;
    op.extensions.insert( rte_new );

    serialization_mode_controller::mode_guard guard( hive::protocol::transaction_serialization_type::legacy );
    operation legacy_op = op;
    const std::string legacy_json = fc::json::to_string( legacy_op );
    BOOST_REQUIRE( legacy_json.find( "[[1,{\"pair_id\":3}]]" ) != std::string::npos );
    operation parsed = fc::json::from_string( legacy_json, fc::json::format_validation_mode::full ).as< operation >();
    BOOST_REQUIRE( fc::sha256::hash( parsed.get< recurrent_transfer_operation >() ) == fc::sha256::hash( op ) );
  }
  FC_LOG_AND_RETHROW();
}

BOOST_AUTO_TEST_CASE( pow2_work_test )
{
  try
  {
    pow2_work work_legacy, work_new;

    BOOST_CHECK_NO_THROW(
      work_legacy = serialize_with_legacy< pow2_work >(
        "[0,{\"input\":{\"worker_account\":\"alice\",\"prev_block\":\"abcdef\",\"nonce\":1050},\"pow_summary\":0}]", // condenser_api output
        hive::protocol::transaction_serialization_type::legacy
      );
    );

    BOOST_CHECK_NO_THROW(
      work_new = serialize_with_legacy< pow2_work >(
        "{\"type\":\"pow2\",\"value\":{\"input\":{\"worker_account\":\"alice\",\"prev_block\":\"abcdef\",\"nonce\":1050},\"pow_summary\":0}}", // block_api output
        hive::protocol::transaction_serialization_type::hf26
      );
    );

    test_static_variant_same( work_legacy, work_new );
  }
  FC_LOG_AND_RETHROW();
}

BOOST_AUTO_TEST_CASE( legacy_operation_test )
{
  try
  {
    transfer_operation op_new, op_legacy;

    BOOST_CHECK_NO_THROW(
      op_legacy = serialize_with_legacy< operation >(
        "[\"transfer\",{\"from\":\"alice\",\"to\":\"bob\",\"amount\":\"1.234 TESTS\",\"memo\":\"test\"}]", // condenser_api output
        hive::protocol::transaction_serialization_type::legacy
      ).get< transfer_operation >();
    );

    BOOST_CHECK_NO_THROW(
      op_new = serialize_with_legacy< operation >(
        "{\"type\":\"transfer_operation\",\"value\":{\"from\":\"alice\",\"to\":\"bob\",\"amount\":{\"amount\":\"1234\",\"precision\":3,\"nai\":\"@@000000021\"},\"memo\":\"test\"}}", // block_api output
        hive::protocol::transaction_serialization_type::hf26
      ).get< transfer_operation >();
    );

    BOOST_REQUIRE( fc::sha256::hash( op_new ) == fc::sha256::hash( op_legacy ) );
  }
  FC_LOG_AND_RETHROW();
}

BOOST_AUTO_TEST_CASE( block_header_test )
{
  try
  {
    block_header_extensions ex_legacy, ex_new;

    BOOST_CHECK_NO_THROW(
      ex_legacy = serialize_with_legacy< block_header_extensions >(
        "[\"version\",\"1.2.3\"]", // condenser_api output
        hive::protocol::transaction_serialization_type::legacy
      );
    );

    BOOST_CHECK_NO_THROW(
      ex_new = serialize_with_legacy< block_header_extensions >(
        "{\"type\":\"version\",\"value\":\"1.2.3\"}", // block_api output
        hive::protocol::transaction_serialization_type::hf26
      );
    );

    test_static_variant_same( ex_legacy, ex_new );
  }
  FC_LOG_AND_RETHROW();
}

BOOST_AUTO_TEST_CASE( hardfork_version_test )
{
  try
  {
    BOOST_REQUIRE_EQUAL( string( hardfork_version( 1, 2 ) ), "1.2.0" );

    fc::variant ver_str( "3.0.0" );
    hardfork_version ver;
    fc::from_variant( ver_str, ver );
    BOOST_REQUIRE( ver == hardfork_version( 3, 0 ) );

    ver_str = fc::variant( "0.0.0" );
    fc::from_variant( ver_str, ver );
    BOOST_REQUIRE( ver == hardfork_version() );

    ver_str = fc::variant( "1.0.0" );
    fc::from_variant( ver_str, ver );
    BOOST_REQUIRE( ver == hardfork_version( 1, 0 ) );

    ver_str = fc::variant( "1_0_0" );
    fc::from_variant( ver_str, ver );
    BOOST_REQUIRE( ver == hardfork_version( 1, 0 ) );

    ver_str = fc::variant( "12.34.00" );
    fc::from_variant( ver_str, ver );
    BOOST_REQUIRE( ver == hardfork_version( 12, 34 ) );

    ver_str = fc::variant( "256.0.0" );
    HIVE_REQUIRE_THROW( fc::from_variant( ver_str, ver ), fc::exception );

    ver_str = fc::variant( "0.256.0" );
    HIVE_REQUIRE_THROW( fc::from_variant( ver_str, ver ), fc::exception );

    ver_str = fc::variant( "0.0.1" );
    fc::from_variant( ver_str, ver );
    BOOST_REQUIRE( ver == hardfork_version( 0, 0 ) );

    ver_str = fc::variant( "1.0" );
    HIVE_REQUIRE_THROW( fc::from_variant( ver_str, ver ), fc::exception );

    ver_str = fc::variant( "1.0.0.1" );
    HIVE_REQUIRE_THROW( fc::from_variant( ver_str, ver ), fc::exception );
  }
  FC_LOG_AND_RETHROW();
}

BOOST_AUTO_TEST_CASE( min_block_size )
{
  signed_block b;
  while( b.witness.length() < HIVE_MIN_ACCOUNT_NAME_LENGTH )
    b.witness += 'a';
  size_t min_size = fc::raw::pack_size( b );
  BOOST_CHECK_EQUAL( min_size, HIVE_MIN_BLOCK_SIZE );
}

BOOST_AUTO_TEST_CASE( legacy_signed_transaction )
{
  using hive::plugins::condenser_api::annotated_signed_transaction;

  signed_transaction tx;
  vote_operation op;
  op.voter = "alice";
  op.author = "bob";
  op.permlink = "foobar";
  op.weight = HIVE_100_PERCENT;
  tx.ref_block_num = 4000;
  tx.ref_block_prefix = 4000000000;
  tx.expiration = fc::time_point_sec( 1514764800 );
  tx.operations.push_back( op );

  signed_transaction tx2 = signed_transaction( serialize_with_legacy< annotated_signed_transaction >(
      "{\"ref_block_num\":4000,\"ref_block_prefix\":4000000000,\"expiration\":\"2018-01-01T00:00:00\",\"operations\":[[\"vote\",{\"voter\":\"alice\",\"author\":\"bob\",\"permlink\":\"foobar\",\"weight\":10000}]],\"extensions\":[],\"signatures\":[\"\"]}",
      transaction_serialization_type::legacy ) );
  
  auto _tx = hive::chain::full_transaction_type::create_from_signed_transaction( tx, hive::protocol::pack_type::legacy, false /* cache this transaction */);
  auto _tx2 = hive::chain::full_transaction_type::create_from_signed_transaction( tx2, hive::protocol::pack_type::legacy, false /* cache this transaction */);
  BOOST_REQUIRE( _tx->get_transaction_id() == _tx2->get_transaction_id() );

  BOOST_CHECK_NO_THROW(
    serialize_with_legacy< annotated_signed_transaction >(
      "{\"ref_block_num\": 41047, \"ref_block_prefix\": 4089157749, \"expiration\": \"2018-03-28T19:05:47\", \"operations\": [[\"witness_update\", {\"owner\": \"test\", \"url\": \"foo\", \"block_signing_key\": \"STM1111111111111111111111111111111114T1Anm\", \"props\": {\"account_creation_fee\": \"0.500 TESTS\", \"maximum_block_size\": 65536, \"hbd_interest_rate\": 0}, \"fee\": \"0.000 TESTS\"}]], \"extensions\": [], \"signatures\": [\"1f1b2d47427a46513777ae9ed032b761b504423b18350e673beb991a1b52d2381c26c36368f9cc4a72c9de3cc16bca83b269c2ea1960e28647caf151e17c35bf3f\"]}",
      transaction_serialization_type::legacy )
  );

  BOOST_CHECK_NO_THROW(
    serialize_with_legacy< annotated_signed_transaction >(
      "{\"ref_block_num\": 41047, \"ref_block_prefix\": 4089157749, \"expiration\": \"2018-03-28T19:05:47\", \"operations\": [[\"witness_update\", {\"owner\": \"test\", \"url\": \"foo\", \"block_signing_key\": \"STM82m7LE1Hxf4SqGUYiUzL62mLyqAZmcGNEz33hJ1P3FTa6a8hws\", \"props\": {\"account_creation_fee\": \"0.500 TESTS\", \"maximum_block_size\": 65536, \"hbd_interest_rate\": 0}, \"fee\": \"0.000 TESTS\"}]], \"extensions\": [], \"signatures\": [\"1f1b2d47427a46513777ae9ed032b761b504423b18350e673beb991a1b52d2381c26c36368f9cc4a72c9de3cc16bca83b269c2ea1960e28647caf151e17c35bf3f\"]}",
      transaction_serialization_type::legacy )
  );
}

BOOST_AUTO_TEST_CASE( static_variant_json_test )
{
  try
  {
    typedef static_variant<
            transfer_operation,
            comment_operation
          > test_operation;

    test_operation op;
    op = transfer_operation();

    auto json_str = fc::json::to_string( op );
    BOOST_CHECK_EQUAL( json_str, "{\"type\":\"transfer_operation\",\"value\":{\"from\":\"\",\"to\":\"\",\"amount\":{\"amount\":\"0\",\"precision\":3,\"nai\":\"@@000000021\"},\"memo\":\"\"}}" );

    json_str = "{\"type\":\"transfer_operation\",\"value\":{\"from\":\"foo\",\"to\":\"bar\",\"amount\":{\"amount\":\"1000\",\"precision\":3,\"nai\":\"@@000000021\"},\"memo\":\"\"}}";
    from_variant( fc::json::from_string( json_str, fc::json::format_validation_mode::full ), op );
    BOOST_CHECK_EQUAL( op.which(), 0 );

    transfer_operation t = op.get< transfer_operation >();
    BOOST_CHECK_EQUAL( t.from, "foo" );
    BOOST_CHECK_EQUAL( t.to, "bar" );
    BOOST_CHECK_EQUAL( t.amount, asset( 1000, HIVE_SYMBOL ) );
    BOOST_CHECK_EQUAL( t.memo, "" );

    json_str = "{\"type\":1,\"value\":{\"parent_author\":\"foo\",\"parent_permlink\":\"bar\",\"author\":\"foo1\",\"permlink\":\"bar1\",\"title\":\"\",\"body\":\"\",\"json_metadata\":\"\"}}";

    from_variant( fc::json::from_string( json_str, fc::json::format_validation_mode::full ), op );
    BOOST_CHECK_EQUAL( op.which(), 1 );

    comment_operation c = op.get< comment_operation >();
    BOOST_CHECK_EQUAL( c.parent_author, "foo" );
    BOOST_CHECK_EQUAL( c.parent_permlink, "bar" );
    BOOST_CHECK_EQUAL( c.author, "foo1" );
    BOOST_CHECK_EQUAL( c.permlink, "bar1" );
    BOOST_CHECK_EQUAL( c.title, "" );
    BOOST_CHECK_EQUAL( c.body, "" );
    BOOST_CHECK( c.json_metadata == "" );

    json_str = "{\"type\":\"not_a_type\",\"value\":{\"from\":\"foo\",\"to\":\"bar\",\"amount\":{\"amount\":\"1000\",\"precision\":3,\"nai\":\"@@000000021\"},\"memo\":\"\"}}";
    HIVE_REQUIRE_THROW( from_variant( fc::json::from_string( json_str, fc::json::format_validation_mode::full ), op ), fc::assert_exception );
  }
  FC_LOG_AND_RETHROW();
}

BOOST_AUTO_TEST_CASE( asset_symbol_type_test )
{
  try
  {
    uint32_t asset_num = 10000000 << HIVE_NAI_SHIFT;  // Shift NAI value in to position
    asset_num |= SMT_ASSET_NUM_CONTROL_MASK;          // Flip the control bit
    asset_num |= 3;                                   // Add the precision

    auto symbol = asset_symbol_type::from_asset_num( asset_num );

    BOOST_REQUIRE( symbol == asset_symbol_type::from_nai( 100000006, 3 ) );
    BOOST_REQUIRE( symbol == asset_symbol_type::from_nai_string( "@@100000006", 3 ) );
    BOOST_REQUIRE( asset_num == asset_symbol_type::asset_num_from_nai( 100000006, 3 ) );
    BOOST_REQUIRE_EQUAL( symbol.to_nai_string(), "@@100000006" );
    BOOST_REQUIRE_EQUAL( symbol.to_nai(), 100000006 );
    BOOST_REQUIRE_EQUAL( symbol.asset_num, asset_num );
    BOOST_REQUIRE_EQUAL( symbol.space(), asset_symbol_type::asset_symbol_space::smt_nai_space );
    BOOST_REQUIRE( symbol.get_paired_symbol() == asset_symbol_type::from_asset_num( asset_num ^ SMT_ASSET_NUM_VESTING_MASK ) );
    BOOST_REQUIRE( asset_symbol_type::from_nai( symbol.to_nai(), 3 ) == symbol );

    asset_symbol_type hive = asset_symbol_type::from_asset_num( HIVE_ASSET_NUM_HIVE );
    asset_symbol_type hbd = asset_symbol_type::from_asset_num( HIVE_ASSET_NUM_HBD );
    asset_symbol_type vests = asset_symbol_type::from_asset_num( HIVE_ASSET_NUM_VESTS );

    BOOST_REQUIRE_EQUAL( hive.space(), asset_symbol_type::asset_symbol_space::legacy_space );
    BOOST_REQUIRE_EQUAL( hbd.space(), asset_symbol_type::asset_symbol_space::legacy_space );
    BOOST_REQUIRE_EQUAL( vests.space(), asset_symbol_type::asset_symbol_space::legacy_space );

    BOOST_REQUIRE( asset_symbol_type::from_nai( hive.to_nai(), HIVE_PRECISION_HIVE ) == hive );
    BOOST_REQUIRE( asset_symbol_type::from_nai( hbd.to_nai(), HIVE_PRECISION_HBD ) == hbd );
    BOOST_REQUIRE( asset_symbol_type::from_nai( vests.to_nai(), HIVE_PRECISION_VESTS ) == vests );

    HIVE_REQUIRE_THROW( asset_symbol_type::from_nai_string( "@@100000006", HIVE_ASSET_MAX_DECIMALS + 1 ), fc::assert_exception ); // More than max decimals
    HIVE_REQUIRE_THROW( asset_symbol_type::from_nai_string( "@0100000006", 3 ), fc::assert_exception );                           // Invalid NAI prefix
    HIVE_REQUIRE_THROW( asset_symbol_type::from_nai_string( "@@00000006", 3 ), fc::assert_exception );                            // Length too short
    HIVE_REQUIRE_THROW( asset_symbol_type::from_nai_string( "@@0100000006", 3 ), fc::assert_exception );                          // Length too long
    HIVE_REQUIRE_THROW( asset_symbol_type::from_nai_string( "@@invalid00", 3 ), fc::exception );                                  // Boost lexical bad cast
    HIVE_REQUIRE_THROW( asset_symbol_type::from_nai_string( nullptr, 3 ), fc::exception );                                        // Null pointer
  }
  FC_LOG_AND_RETHROW();
}

BOOST_AUTO_TEST_CASE( unpack_clear_test )
{
  try
  {
    signed_block b1;

    for ( int i = 0; i < 10; i++ )
    {
      signed_transaction tx;

      vote_operation op;
      op.voter = "alice";
      op.author = "bob";
      op.permlink = "permlink1";
      op.weight = HIVE_100_PERCENT;
      tx.operations.push_back( op );

      vote_operation op2;
      op2.voter = "charlie";
      op2.author = "sam";
      op2.permlink = "permlink2";
      op2.weight = HIVE_100_PERCENT;
      tx.operations.push_back( op2 );

      tx.ref_block_num = 1000;
      tx.ref_block_prefix = 1000000000;
      tx.expiration = fc::time_point_sec( 1514764800 + i );

      b1.transactions.push_back( tx );
    }

    signed_block b2;

    for ( int i = 0; i < 20; i++ )
    {
      signed_transaction tx;
      vote_operation op;
      op.voter = "dave";
      op.author = "greg";
      op.permlink = "foobar";
      op.weight = HIVE_100_PERCENT/2;
      tx.ref_block_num = 4000;
      tx.ref_block_prefix = 4000000000;
      tx.expiration = fc::time_point_sec( 1714764800 + i );
      tx.operations.push_back( op );

      b2.transactions.push_back( tx );
    }

    std::vector<char> ss2_vector = fc::raw::pack_to_vector(b2);
    std::vector<char> ss1_vector = fc::raw::pack_to_vector(b1);

    signed_block unpacked_block;
    fc::raw::unpack_from_vector( ss2_vector, unpacked_block );

    // This operation should completely overwrite signed block 'b2'
    fc::raw::unpack_from_vector( ss1_vector, unpacked_block );

    BOOST_REQUIRE_EQUAL( b1.transactions.size(), unpacked_block.transactions.size() );
    for ( size_t i = 0; i < unpacked_block.transactions.size(); i++ )
    {
      signed_transaction tx = unpacked_block.transactions[ i ];
      BOOST_REQUIRE_EQUAL( unpacked_block.transactions[ i ].operations.size(), b1.transactions[ i ].operations.size() );

      vote_operation op = tx.operations[ 0 ].get< vote_operation >();
      BOOST_REQUIRE_EQUAL( op.voter, "alice" );
      BOOST_REQUIRE_EQUAL( op.author, "bob" );
      BOOST_REQUIRE_EQUAL( op.permlink, "permlink1" );
      BOOST_REQUIRE_EQUAL( op.weight, HIVE_100_PERCENT );

      vote_operation op2 = tx.operations[ 1 ].get< vote_operation >();
      BOOST_REQUIRE_EQUAL( op2.voter, "charlie" );
      BOOST_REQUIRE_EQUAL( op2.author, "sam" );
      BOOST_REQUIRE_EQUAL( op2.permlink, "permlink2" );
      BOOST_REQUIRE_EQUAL( op2.weight, HIVE_100_PERCENT );

      BOOST_REQUIRE_EQUAL( tx.ref_block_num, 1000 );
      BOOST_REQUIRE_EQUAL( tx.ref_block_prefix, 1000000000 );
      BOOST_REQUIRE_EQUAL( tx.expiration, fc::time_point_sec( 1514764800 + i ) );
    }
  }
  FC_LOG_AND_RETHROW();
}

BOOST_AUTO_TEST_CASE( unpack_recursion_test )
{
  try
  {
    std::stringstream ss;
    int recursion_level = 100000;
    uint64_t allocation_per_level = 500000;

    for ( int i = 0; i < recursion_level; i++ )
    {
      fc::raw::pack( ss, unsigned_int( allocation_per_level ) );
      fc::raw::pack( ss, static_cast< uint8_t >( variant::array_type ) );
    }

    std::vector< fc::variant > v;
    HIVE_REQUIRE_THROW( fc::raw::unpack( ss, v ), fc::assert_exception );
  }
  FC_LOG_AND_RETHROW();
}

BOOST_AUTO_TEST_CASE( unpack_array_limit_test )
{
  try
  {
    std::stringstream ss;
    fc::raw::pack( ss, unsigned_int( MAX_ARRAY_ALLOC_SIZE-1 ) );
    for( int i = 0; i < MAX_ARRAY_ALLOC_SIZE-1; ++i )
      fc::raw::pack( ss, static_cast< uint8_t >( i % 256 ) );

    std::vector< uint8_t > v;
    fc::raw::unpack( ss, v );

    // now increase size by one
    fc::raw::pack( ss, static_cast< uint8_t >( (MAX_ARRAY_ALLOC_SIZE-1) % 256 ) );
    ss.seekp( 0 );
    fc::raw::pack( ss, unsigned_int( MAX_ARRAY_ALLOC_SIZE ) );
    ss.seekg( 0 );
    v.clear();
    HIVE_REQUIRE_THROW( fc::raw::unpack( ss, v ), fc::assert_exception );
  }
  FC_LOG_AND_RETHROW();
}

BOOST_AUTO_TEST_CASE( incorrect_json_deserialization )
{
  try
  {
    std::string _content =
R"([{
    "endpoint": "2.59.255.86:2001",
    "last_seen_time": "2024-11-13T10:00:10",
    "last_connection_disposition": "last_connection_handshaking_failed",
    "la
)";

    const std::string _path = "output.txt";
    std::ofstream _file( _path );
    _file << _content;
    _file.close();

    BOOST_REQUIRE_THROW( fc::json::from_string( _content, fc::json::format_validation_mode::full ), fc::parse_error_exception );
    BOOST_REQUIRE_THROW( fc::json::from_file( _path, fc::json::format_validation_mode::full ), fc::parse_error_exception );
  }
  FC_LOG_AND_RETHROW();
}

BOOST_AUTO_TEST_SUITE_END()
#endif
