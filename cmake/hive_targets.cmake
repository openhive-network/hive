# Boost for the shared variant (HIVE_BUILD_SHARED_LIBS), given the Boost libraries FindBoost returned, which may be the
# static archives it found first for a static target: their shared libraries instead, so that a process holds one copy
# of Boost, as of every other library. Boost.Test stays static: only test executables use it, each with its own main.
# Sets <result_var> to the libraries to link.
FUNCTION( HIVE_SHARED_BOOST_LIBRARIES result_var )
  SET( _libraries )
  FOREACH( _library ${ARGN} )
    IF( _library MATCHES "^(.*)\\${CMAKE_STATIC_LIBRARY_SUFFIX}$" AND NOT _library MATCHES "unit_test_framework" )
      SET( _shared_library "${CMAKE_MATCH_1}${CMAKE_SHARED_LIBRARY_SUFFIX}" )
      IF( NOT EXISTS "${_shared_library}" )
        MESSAGE( FATAL_ERROR "HIVE_BUILD_SHARED_LIBS needs Boost's shared libraries, but only ${_library} is installed "
                             "(scripts/install_shared_boost.sh builds them)" )
      ENDIF()
      SET( _library "${_shared_library}" )
    ENDIF()
    LIST( APPEND _libraries ${_library} )
  ENDFOREACH()
  SET( ${result_var} ${_libraries} PARENT_SCOPE )
ENDFUNCTION()

MACRO( ADD_TARGET_BOOST_LIBRARIES target_name components )
    SET( BOOST_COMPONENTS ${components} )

    LIST ( TRANSFORM BOOST_COMPONENTS PREPEND "Boost::" OUTPUT_VARIABLE _boost_implicit_targets )

    MESSAGE ( STATUS ${_boost_implicit_targets} )

    SET( Boost_NO_BOOST_CMAKE ON CACHE STRING "ON or OFF" FORCE )

    SET ( ORIGINAL_LIB_SUFFIXES ${CMAKE_FIND_LIBRARY_SUFFIXES} )
    SET ( ORIGINAL_Boost_USE_STATIC_LIBS ${Boost_USE_STATIC_LIBS} )

    GET_TARGET_PROPERTY(_target_type ${target_name} TYPE)

    MESSAGE( STATUS "Setting up Boost libraries for target: ${target_name} defined as: ${_target_type}" )

    SET( _boost_shared OFF )

    IF (_target_type  STREQUAL "EXECUTABLE" AND NOT HIVE_BUILD_SHARED_LIBS)
      # Executable can always link against static Boost libraries, to reduce binary dependencies
      SET( Boost_USE_STATIC_LIBS ON CACHE STRING "ON or OFF" FORCE )
      SET( CMAKE_FIND_LIBRARY_SUFFIXES ${CMAKE_STATIC_LIBRARY_SUFFIX} )

    ELSEIF (_target_type  STREQUAL "SHARED_LIBRARY" OR _target_type  STREQUAL "EXECUTABLE")
      # Shared library shall always link against shared Boost libraries, and so does an executable of the shared
      # variant, which shares Boost with the libraries it loads
      SET( Boost_USE_STATIC_LIBS OFF CACHE STRING "ON or OFF" FORCE )
      SET( CMAKE_FIND_LIBRARY_SUFFIXES ".so")
      SET( _boost_shared ON )

    ELSE() 
      # Nothing to do for static libraries - they does not need to know dependencies at library level, since all symbols must be finally solved at .so or exec level
      #FIND_PACKAGE( Boost 1.74 REQUIRED COMPONENTS ${BOOST_COMPONENTS} )
      GET_TARGET_PROPERTY(_target_PIC ${target_name} POSITION_INDEPENDENT_CODE)

      IF ( ${_target_PIC} )
        MESSAGE( STATUS "Target: ${target_name} requires boost dynamic linkage" )
        SET( Boost_USE_STATIC_LIBS OFF CACHE STRING "ON or OFF" FORCE )
        SET( CMAKE_FIND_LIBRARY_SUFFIXES ".so")
        SET( _boost_shared ON )
      ELSE()
        MESSAGE( STATUS "Target: ${target_name} can use boost static linkage" )
        SET( Boost_USE_STATIC_LIBS ON CACHE STRING "ON or OFF" FORCE )
        SET( CMAKE_FIND_LIBRARY_SUFFIXES ${CMAKE_STATIC_LIBRARY_SUFFIX} )
      ENDIF()

    ENDIF ()

    FIND_PACKAGE( Boost 1.74 REQUIRED COMPONENTS ${BOOST_COMPONENTS} )

    IF ( HIVE_BUILD_SHARED_LIBS AND _boost_shared )
      HIVE_SHARED_BOOST_LIBRARIES( _boost_libraries ${Boost_LIBRARIES} )
      TARGET_LINK_LIBRARIES( ${target_name} INTERFACE ${_boost_libraries} )
    ELSE()
      TARGET_LINK_LIBRARIES( ${target_name} INTERFACE ${Boost_LIBRARIES} )
    ENDIF()

    MESSAGE ( STATUS "Detected boost libs: ${Boost_LIBRARIES}" )

    SET( CMAKE_FIND_LIBRARY_SUFFIXES ${ORIGINAL_LIB_SUFFIXES} )
    SET( Boost_USE_STATIC_LIBS ${ORIGINAL_Boost_USE_STATIC_LIBS} )

    TARGET_INCLUDE_DIRECTORIES( ${target_name} INTERFACE ${Boost_INCLUDE_DIR} )

ENDMACRO()

# Drops the library paths a find module cached for package_name, so the next FIND_PACKAGE searches
# again with the current CMAKE_FIND_LIBRARY_SUFFIXES instead of reusing another lookup's result.
MACRO( _HIVE_UNSET_PACKAGE_LIBRARIES package_name )
  FOREACH( _suffix LIBRARY LIBRARY_RELEASE LIBRARY_DEBUG LIBRARIES )
    UNSET( ${package_name}_${_suffix} CACHE )
    UNSET( ${package_name}_${_suffix} )
  ENDFOREACH()
ENDMACRO()

MACRO( ADD_TARGET_PACKAGE_LIBRARIES target_name _package_name use_static_libs )

  SET( ORIGINAL_LIB_SUFFIXES ${CMAKE_FIND_LIBRARY_SUFFIXES} )

  STRING(TOUPPER ${_package_name} package_name)

  IF ( ${use_static_libs} )
    MESSAGE( STATUS "Setting up ${_package_name} STATIC libraries for target: ${target_name}" )
    SET(CMAKE_FIND_LIBRARY_SUFFIXES ${CMAKE_STATIC_LIBRARY_SUFFIX})
    SET( ${package_name}_USE_STATIC_LIBS TRUE )
  ELSE() 
    MESSAGE( STATUS "Setting up ${_package_name} SHARED libraries for target: ${target_name}" )
    SET(CMAKE_FIND_LIBRARY_SUFFIXES ".so")
    SET( ${package_name}_USE_STATIC_LIBS FALSE )
  ENDIF ()

  # e.g. FindOpenSSL looking up a static libcrypto caches a static ZLIB_LIBRARY_RELEASE
  _HIVE_UNSET_PACKAGE_LIBRARIES( ${package_name} )

  FIND_PACKAGE( ${_package_name} REQUIRED )

  IF (${${package_name}_FOUND})
    target_compile_definitions( ${target_name} INTERFACE HAS_${package_name} )
  ENDIF()

  TARGET_INCLUDE_DIRECTORIES( ${target_name} INTERFACE ${${package_name}_INCLUDE_DIRS} )
  TARGET_LINK_LIBRARIES( ${target_name} INTERFACE ${${package_name}_LIBRARIES} )

  MESSAGE ( STATUS "Detected ${_package_name} libs: ${${package_name}_LIBRARIES}" )

  UNSET (${package_name}_USE_STATIC_LIBS CACHE)
  UNSET (${package_name}_USE_STATIC_LIBS )
  _HIVE_UNSET_PACKAGE_LIBRARIES( ${package_name} )

  SET( CMAKE_FIND_LIBRARY_SUFFIXES ${ORIGINAL_LIB_SUFFIXES} )

ENDMACRO()


MACRO( ADD_TARGET_OPENSSL_LIBRARIES target_name use_static_libs )

  IF ( ${use_static_libs} )
    MESSAGE( STATUS "Setting up OpenSSL STATIC libraries for target: ${target_name}" )
    SET( OPENSSL_USE_STATIC_LIBS TRUE )
  ELSE() 
    MESSAGE( STATUS "Setting up OpenSSL SHARED libraries for target: ${target_name}" )
  ENDIF ()

  FIND_PACKAGE( OpenSSL REQUIRED )

  TARGET_LINK_LIBRARIES( ${target_name} INTERFACE ${OPENSSL_LIBRARIES} )

  MESSAGE ( STATUS "Detected OpenSSL libs: ${OPENSSL_LIBRARIES}" )

  UNSET ( OPENSSL_USE_STATIC_LIBS )
  UNSET (OPENSSL_DIR CACHE  )
  UNSET (OPENSSL_LIBRARIES CACHE)
  UNSET (OPENSSL_VERSION CACHE)
  UNSET (OPENSSL_CRYPTO_LIBRARY CACHE )
  UNSET (OPENSSL_SSL_LIBRARY CACHE )
  UNSET (OPENSSL_FOUND CACHE )

ENDMACRO()

# Allows to define Hive project specific executable target.
# By default, this target depends on Boost libraries defined in ADD_TARGET_BOOST_LIBRARIES.
# In very rare cases when this is not needed, linker will skip such libraries...

MACRO( ADD_HIVE_EXECUTABLE)
  SET(multiValueArgs SOURCES LIBRARIES)
  SET(OPTIONS "")
  SET(oneValueArgs NAME )

  CMAKE_PARSE_ARGUMENTS( HIVE_EXE "${OPTIONS}" "${oneValueArgs}" "${multiValueArgs}" ${ARGN} )

  ADD_EXECUTABLE( ${HIVE_EXE_NAME} ${HIVE_EXE_SOURCES} )

  FIND_PACKAGE( Gperftools QUIET )
  IF( GPERFTOOLS_FOUND )
    MESSAGE( STATUS "Found gperftools; compiling ${HIVE_EXE_NAME} with TCMalloc")
    LIST( APPEND PLATFORM_SPECIFIC_LIBS tcmalloc )
  endif()

  TARGET_LINK_LIBRARIES( ${HIVE_EXE_NAME} PUBLIC
     ${HIVE_EXECUTABLE_RUNTIME_LINK_FLAGS}

     ${HIVE_EXE_LIBRARIES}

#     ${CMAKE_DL_LIBS}
#     ${PLATFORM_SPECIFIC_LIBS}
    )

  set(_libs )

  GET_TARGET_PROPERTY(_libs ${HIVE_EXE_NAME} LINK_LIBRARIES)

  MESSAGE ( STATUS "Target libraries before adding boost: ${_libs} " )



  #ADD_TARGET_BOOST_LIBRARIES( ${HIVE_EXE_NAME} )

  

  set(_libs )

  GET_TARGET_PROPERTY(_libs ${HIVE_EXE_NAME} LINK_LIBRARIES)

  MESSAGE ( STATUS "Target libraries after adding boost: ${_libs} " )

  # needed to correctly print crash stacktrace
  SET_TARGET_PROPERTIES( ${HIVE_EXE_NAME} PROPERTIES ENABLE_EXPORTS true)

  IF( CLANG_TIDY_EXE )
    SET_TARGET_PROPERTIES( ${HIVE_EXE_NAME} PROPERTIES CXX_CLANG_TIDY "${DO_CLANG_TIDY}" )
  ENDIF()

  INSTALL( TARGETS ${HIVE_EXE_NAME}
     RUNTIME DESTINATION bin
     LIBRARY DESTINATION lib
     ARCHIVE DESTINATION lib
  )

ENDMACRO()
