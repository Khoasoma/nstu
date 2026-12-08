function(nstu_enable_test_assertions target)
    if(MSVC)
        target_compile_options(${target} PRIVATE "/FI${CMAKE_CURRENT_FUNCTION_LIST_DIR}/assertions_enabled.hpp")
    else()
        target_compile_options(${target} PRIVATE -UNDEBUG)
    endif()
endfunction()

add_executable(nstu_protocol_tests protocol_tests.cpp)
target_link_libraries(nstu_protocol_tests PRIVATE nstu_common)
nstu_enable_warnings(nstu_protocol_tests)
nstu_enable_test_assertions(nstu_protocol_tests)
add_test(NAME nstu.protocol COMMAND nstu_protocol_tests)

add_executable(nstu_contest_discovery_tests contest_discovery_tests.cpp)
target_link_libraries(nstu_contest_discovery_tests PRIVATE nstu_common)
nstu_enable_warnings(nstu_contest_discovery_tests)
nstu_enable_test_assertions(nstu_contest_discovery_tests)
add_test(NAME nstu.contest_discovery COMMAND nstu_contest_discovery_tests)

add_executable(nstu_contest_room_protocol_tests contest_room_protocol_tests.cpp)
target_link_libraries(nstu_contest_room_protocol_tests PRIVATE nstu_common)
nstu_enable_warnings(nstu_contest_room_protocol_tests)
nstu_enable_test_assertions(nstu_contest_room_protocol_tests)
add_test(NAME nstu.contest_room_protocol COMMAND nstu_contest_room_protocol_tests)

add_executable(nstu_contest_package_tests contest_package_tests.cpp)
target_link_libraries(nstu_contest_package_tests PRIVATE nstu_common)
nstu_enable_warnings(nstu_contest_package_tests)
nstu_enable_test_assertions(nstu_contest_package_tests)
add_test(NAME nstu.contest_package COMMAND nstu_contest_package_tests)

add_executable(nstu_answer_journal_tests answer_journal_tests.cpp)
target_link_libraries(nstu_answer_journal_tests PRIVATE nstu_common)
nstu_enable_warnings(nstu_answer_journal_tests)
nstu_enable_test_assertions(nstu_answer_journal_tests)
add_test(NAME nstu.answer_journal COMMAND nstu_answer_journal_tests)

add_executable(nstu_protocol_headers_tests protocol_headers_tests.cpp)
target_link_libraries(nstu_protocol_headers_tests PRIVATE nstu_common)
nstu_enable_warnings(nstu_protocol_headers_tests)
nstu_enable_test_assertions(nstu_protocol_headers_tests)
add_test(NAME nstu.protocol_headers COMMAND nstu_protocol_headers_tests)

# Fleet reboot-to-restore wire formats.  Pure codecs, so they are tested on
# every platform rather than behind the Windows-only guard below.
add_executable(nstu_uwf_fleet_codec_tests uwf_fleet_codec_tests.cpp)
target_link_libraries(nstu_uwf_fleet_codec_tests PRIVATE nstu_common)
nstu_enable_warnings(nstu_uwf_fleet_codec_tests)
nstu_enable_test_assertions(nstu_uwf_fleet_codec_tests)
add_test(NAME nstu.uwf_fleet_codec COMMAND nstu_uwf_fleet_codec_tests)

add_executable(nstu_uwf_overlay_report_tests uwf_overlay_report_tests.cpp)
target_link_libraries(nstu_uwf_overlay_report_tests PRIVATE nstu_common)
nstu_enable_warnings(nstu_uwf_overlay_report_tests)
nstu_enable_test_assertions(nstu_uwf_overlay_report_tests)
add_test(NAME nstu.uwf_overlay_report COMMAND nstu_uwf_overlay_report_tests)

add_executable(nstu_audit_tests audit_tests.cpp)
target_link_libraries(nstu_audit_tests PRIVATE nstu_common)
nstu_enable_warnings(nstu_audit_tests)
nstu_enable_test_assertions(nstu_audit_tests)
add_test(NAME nstu.audit COMMAND nstu_audit_tests)

add_executable(nstu_exam_sync_tests exam_sync_tests.cpp)
target_link_libraries(nstu_exam_sync_tests PRIVATE nstu_common)
nstu_enable_warnings(nstu_exam_sync_tests)
nstu_enable_test_assertions(nstu_exam_sync_tests)
add_test(NAME nstu.exam_sync COMMAND nstu_exam_sync_tests)

add_executable(nstu_exam_control_tests exam_control_tests.cpp)
target_link_libraries(nstu_exam_control_tests PRIVATE nstu_common)
nstu_enable_warnings(nstu_exam_control_tests)
nstu_enable_test_assertions(nstu_exam_control_tests)
add_test(NAME nstu.exam_control COMMAND nstu_exam_control_tests)

add_executable(nstu_programming_protocol_tests programming_protocol_tests.cpp)
target_link_libraries(nstu_programming_protocol_tests PRIVATE nstu_common)
nstu_enable_warnings(nstu_programming_protocol_tests)
nstu_enable_test_assertions(nstu_programming_protocol_tests)
add_test(NAME nstu.programming_protocol COMMAND nstu_programming_protocol_tests)

add_executable(nstu_exam_operator_action_tests exam_operator_action_tests.cpp)
target_include_directories(nstu_exam_operator_action_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../server/app")
target_compile_features(nstu_exam_operator_action_tests PRIVATE cxx_std_20)
nstu_enable_warnings(nstu_exam_operator_action_tests)
nstu_enable_test_assertions(nstu_exam_operator_action_tests)
add_test(NAME nstu.exam_operator_action COMMAND nstu_exam_operator_action_tests)

add_executable(nstu_exam_digest_tests exam_digest_tests.cpp)
target_include_directories(nstu_exam_digest_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../common/include")
target_compile_features(nstu_exam_digest_tests PRIVATE cxx_std_20)
nstu_enable_warnings(nstu_exam_digest_tests)
nstu_enable_test_assertions(nstu_exam_digest_tests)
add_test(NAME nstu.exam_digest COMMAND nstu_exam_digest_tests)

add_executable(nstu_exam_telemetry_tests exam_telemetry_tests.cpp)
target_link_libraries(nstu_exam_telemetry_tests PRIVATE nstu_common)
nstu_enable_warnings(nstu_exam_telemetry_tests)
nstu_enable_test_assertions(nstu_exam_telemetry_tests)
add_test(NAME nstu.exam_telemetry COMMAND nstu_exam_telemetry_tests)

add_executable(nstu_exam_telemetry_outbox_tests exam_telemetry_outbox_tests.cpp)
target_link_libraries(nstu_exam_telemetry_outbox_tests PRIVATE nstu_common)
nstu_enable_warnings(nstu_exam_telemetry_outbox_tests)
nstu_enable_test_assertions(nstu_exam_telemetry_outbox_tests)
add_test(NAME nstu.exam_telemetry_outbox COMMAND nstu_exam_telemetry_outbox_tests)

add_executable(nstu_packet_loss_tests packet_loss_tests.cpp)
target_link_libraries(nstu_packet_loss_tests PRIVATE nstu_common)
nstu_enable_warnings(nstu_packet_loss_tests)
nstu_enable_test_assertions(nstu_packet_loss_tests)
add_test(NAME nstu.packet_loss COMMAND nstu_packet_loss_tests)

add_executable(nstu_auth_tests auth_tests.cpp)
target_link_libraries(nstu_auth_tests PRIVATE nstu_common)
nstu_enable_warnings(nstu_auth_tests)
nstu_enable_test_assertions(nstu_auth_tests)
add_test(NAME nstu.auth COMMAND nstu_auth_tests)

add_executable(nstu_secret_store_user_scope_tests secret_store_user_scope_tests.cpp)
target_link_libraries(nstu_secret_store_user_scope_tests PRIVATE nstu_common)
nstu_enable_warnings(nstu_secret_store_user_scope_tests)
nstu_enable_test_assertions(nstu_secret_store_user_scope_tests)
add_test(NAME nstu.secret_store_user_scope COMMAND nstu_secret_store_user_scope_tests)

add_executable(nstu_maintenance_intent_tests maintenance_intent_tests.cpp)
target_link_libraries(nstu_maintenance_intent_tests PRIVATE nstu_common)
nstu_enable_warnings(nstu_maintenance_intent_tests)
nstu_enable_test_assertions(nstu_maintenance_intent_tests)
add_test(NAME nstu.maintenance_intent COMMAND nstu_maintenance_intent_tests)

add_executable(nstu_key_store_tests key_store_tests.cpp)
target_link_libraries(nstu_key_store_tests PRIVATE nstu_common)
nstu_enable_warnings(nstu_key_store_tests)
nstu_enable_test_assertions(nstu_key_store_tests)
add_test(NAME nstu.key_store COMMAND nstu_key_store_tests)

add_executable(nstu_security_state_tests security_state_tests.cpp)
target_link_libraries(nstu_security_state_tests PRIVATE nstu_common)
nstu_enable_warnings(nstu_security_state_tests)
nstu_enable_test_assertions(nstu_security_state_tests)
add_test(NAME nstu.security_state COMMAND nstu_security_state_tests)

add_executable(nstu_telemetry_tests telemetry_tests.cpp)
target_link_libraries(nstu_telemetry_tests PRIVATE nstu_common)
nstu_enable_warnings(nstu_telemetry_tests)
nstu_enable_test_assertions(nstu_telemetry_tests)
add_test(NAME nstu.telemetry COMMAND nstu_telemetry_tests)

add_executable(nstu_support_bundle_tests support_bundle_tests.cpp)
target_link_libraries(nstu_support_bundle_tests PRIVATE nstu_common)
nstu_enable_warnings(nstu_support_bundle_tests)
nstu_enable_test_assertions(nstu_support_bundle_tests)
add_test(NAME nstu.support_bundle COMMAND nstu_support_bundle_tests)

add_executable(nstu_room_profile_tests room_profile_tests.cpp)
target_link_libraries(nstu_room_profile_tests PRIVATE nstu_common)
nstu_enable_warnings(nstu_room_profile_tests)
nstu_enable_test_assertions(nstu_room_profile_tests)
add_test(NAME nstu.room_profile COMMAND nstu_room_profile_tests)

add_executable(nstu_update_manifest_tests update_manifest_tests.cpp)
target_link_libraries(nstu_update_manifest_tests PRIVATE nstu_common)
nstu_enable_warnings(nstu_update_manifest_tests)
nstu_enable_test_assertions(nstu_update_manifest_tests)
add_test(NAME nstu.update_manifest COMMAND nstu_update_manifest_tests)

add_executable(nstu_update_staging_tests update_staging_tests.cpp)
target_link_libraries(nstu_update_staging_tests PRIVATE nstu_common)
nstu_enable_warnings(nstu_update_staging_tests)
nstu_enable_test_assertions(nstu_update_staging_tests)
add_test(NAME nstu.update_staging COMMAND nstu_update_staging_tests)

add_executable(nstu_rate_limiter_tests rate_limiter_tests.cpp)
target_link_libraries(nstu_rate_limiter_tests PRIVATE nstu_common)
nstu_enable_warnings(nstu_rate_limiter_tests)
nstu_enable_test_assertions(nstu_rate_limiter_tests)
add_test(NAME nstu.rate_limiter COMMAND nstu_rate_limiter_tests)

add_executable(nstu_frame_reassembler_tests frame_reassembler_tests.cpp)
target_link_libraries(nstu_frame_reassembler_tests PRIVATE nstu_common)
nstu_enable_warnings(nstu_frame_reassembler_tests)
nstu_enable_test_assertions(nstu_frame_reassembler_tests)
add_test(NAME nstu.frame_reassembler COMMAND nstu_frame_reassembler_tests)

add_executable(nstu_video_transport_tests video_transport_tests.cpp)
target_link_libraries(nstu_video_transport_tests PRIVATE nstu_common)
nstu_enable_warnings(nstu_video_transport_tests)
nstu_enable_test_assertions(nstu_video_transport_tests)
add_test(NAME nstu.video_transport COMMAND nstu_video_transport_tests)

add_executable(nstu_control_channel_tests control_channel_tests.cpp)
target_link_libraries(nstu_control_channel_tests PRIVATE nstu_common)
nstu_enable_warnings(nstu_control_channel_tests)
nstu_enable_test_assertions(nstu_control_channel_tests)
add_test(NAME nstu.control_channel COMMAND nstu_control_channel_tests)

if(WIN32)
    add_executable(nstu_control_channel_native_deadline_tests
        control_channel_native_deadline_tests.cpp)
    target_link_libraries(nstu_control_channel_native_deadline_tests PRIVATE nstu_common)
    nstu_enable_warnings(nstu_control_channel_native_deadline_tests)
    nstu_enable_test_assertions(nstu_control_channel_native_deadline_tests)
    add_test(NAME nstu.control_channel_native_deadline COMMAND nstu_control_channel_native_deadline_tests)

    add_executable(nstu_discovery_tests discovery_tests.cpp)
    target_link_libraries(nstu_discovery_tests PRIVATE nstu_common)
    nstu_enable_warnings(nstu_discovery_tests)
    nstu_enable_test_assertions(nstu_discovery_tests)
    add_test(NAME nstu.discovery COMMAND nstu_discovery_tests)

    add_executable(nstu_pairing_tests pairing_tests.cpp)
    target_link_libraries(nstu_pairing_tests PRIVATE nstu_common)
    nstu_enable_warnings(nstu_pairing_tests)
    nstu_enable_test_assertions(nstu_pairing_tests)
    add_test(NAME nstu.pairing COMMAND nstu_pairing_tests)

    add_executable(nstu_screen_snapshot_tests screen_snapshot_tests.cpp)
    target_link_libraries(nstu_screen_snapshot_tests PRIVATE nstu_common)
    nstu_enable_warnings(nstu_screen_snapshot_tests)
    nstu_enable_test_assertions(nstu_screen_snapshot_tests)
    add_test(NAME nstu.screen_snapshot COMMAND nstu_screen_snapshot_tests)

    if(TARGET nstu_setup_diagnostics)
        add_executable(nstu_diagnostics_tests diagnostics_tests.cpp)
        target_link_libraries(nstu_diagnostics_tests PRIVATE nstu_setup_diagnostics)
        nstu_enable_warnings(nstu_diagnostics_tests)
        nstu_enable_test_assertions(nstu_diagnostics_tests)
        add_test(NAME nstu.diagnostics COMMAND nstu_diagnostics_tests)

        add_executable(nstu_uwf_tests uwf_tests.cpp)
        target_link_libraries(nstu_uwf_tests PRIVATE nstu_setup_diagnostics)
        nstu_enable_warnings(nstu_uwf_tests)
        nstu_enable_test_assertions(nstu_uwf_tests)
        add_test(NAME nstu.uwf COMMAND nstu_uwf_tests)

        add_executable(nstu_uwf_wmi_tests uwf_wmi_tests.cpp)
        target_link_libraries(nstu_uwf_wmi_tests PRIVATE nstu_setup_diagnostics)
        nstu_enable_warnings(nstu_uwf_wmi_tests)
        nstu_enable_test_assertions(nstu_uwf_wmi_tests)
        add_test(NAME nstu.uwf_wmi COMMAND nstu_uwf_wmi_tests)

        add_executable(nstu_diagnostics_startup_tests diagnostics_startup_tests.cpp)
        target_link_libraries(nstu_diagnostics_startup_tests PRIVATE nstu_setup_diagnostics)
        nstu_enable_warnings(nstu_diagnostics_startup_tests)
        nstu_enable_test_assertions(nstu_diagnostics_startup_tests)
        add_test(NAME nstu.diagnostics_startup COMMAND nstu_diagnostics_startup_tests)
    endif()
endif()

add_executable(nstu_iocp_dispatcher_tests iocp_dispatcher_tests.cpp)
target_link_libraries(nstu_iocp_dispatcher_tests PRIVATE nstu_common)
nstu_enable_warnings(nstu_iocp_dispatcher_tests)
nstu_enable_test_assertions(nstu_iocp_dispatcher_tests)
add_test(NAME nstu.iocp_dispatcher COMMAND nstu_iocp_dispatcher_tests)

if(TARGET nstu_server_state)
    add_executable(nstu_programming_broker_tests programming_broker_tests.cpp)
    target_link_libraries(nstu_programming_broker_tests PRIVATE nstu_server_state)
    nstu_enable_warnings(nstu_programming_broker_tests)
    nstu_enable_test_assertions(nstu_programming_broker_tests)
    add_test(NAME nstu.programming_broker COMMAND nstu_programming_broker_tests)

    add_executable(nstu_remote_session_fake_child
        remote_session_fake_child.cpp
        remote_session_fake_child.rc)
    nstu_enable_warnings(nstu_remote_session_fake_child)
    if(MINGW)
        target_link_options(nstu_remote_session_fake_child PRIVATE -municode)
    endif()

    add_executable(nstu_remote_session_process_tests
        remote_session_process_tests.cpp)
    target_link_libraries(nstu_remote_session_process_tests PRIVATE
        nstu_server_state)
    add_dependencies(nstu_remote_session_process_tests
        nstu_remote_session_fake_child)
    nstu_enable_warnings(nstu_remote_session_process_tests)
    nstu_enable_test_assertions(nstu_remote_session_process_tests)
    add_test(NAME nstu.remote_session_process
        COMMAND nstu_remote_session_process_tests)

    add_executable(nstu_server_state_tests server_state_tests.cpp)
    target_link_libraries(nstu_server_state_tests PRIVATE nstu_server_state)
    nstu_enable_warnings(nstu_server_state_tests)
    nstu_enable_test_assertions(nstu_server_state_tests)
    add_test(NAME nstu.server_state COMMAND nstu_server_state_tests)

    add_executable(nstu_classroom_roster_tests classroom_roster_tests.cpp)
    target_link_libraries(nstu_classroom_roster_tests PRIVATE nstu_server_state)
    nstu_enable_warnings(nstu_classroom_roster_tests)
    nstu_enable_test_assertions(nstu_classroom_roster_tests)
    add_test(NAME nstu.classroom_roster COMMAND nstu_classroom_roster_tests)

    add_executable(nstu_operator_role_tests operator_role_tests.cpp)
    target_link_libraries(nstu_operator_role_tests PRIVATE nstu_server_state)
    nstu_enable_warnings(nstu_operator_role_tests)
    nstu_enable_test_assertions(nstu_operator_role_tests)
    add_test(NAME nstu.operator_role COMMAND nstu_operator_role_tests)

    add_executable(nstu_exam_fleet_presentation_tests exam_fleet_presentation_tests.cpp)
    target_link_libraries(nstu_exam_fleet_presentation_tests PRIVATE nstu_server_state)
    nstu_enable_warnings(nstu_exam_fleet_presentation_tests)
    nstu_enable_test_assertions(nstu_exam_fleet_presentation_tests)
    add_test(NAME nstu.exam_fleet_presentation COMMAND nstu_exam_fleet_presentation_tests)

    add_executable(nstu_url_validation_tests url_validation_tests.cpp)
    target_link_libraries(nstu_url_validation_tests PRIVATE nstu_server_state)
    nstu_enable_warnings(nstu_url_validation_tests)
    nstu_enable_test_assertions(nstu_url_validation_tests)
    add_test(NAME nstu.url_validation COMMAND nstu_url_validation_tests)

    add_executable(nstu_power_action_tests power_action_tests.cpp)
    target_link_libraries(nstu_power_action_tests PRIVATE nstu_server_state)
    nstu_enable_warnings(nstu_power_action_tests)
    nstu_enable_test_assertions(nstu_power_action_tests)
    add_test(NAME nstu.power_action COMMAND nstu_power_action_tests)

    add_executable(nstu_wake_on_lan_tests wake_on_lan_tests.cpp)
    target_link_libraries(nstu_wake_on_lan_tests PRIVATE nstu_server_state)
    nstu_enable_warnings(nstu_wake_on_lan_tests)
    nstu_enable_test_assertions(nstu_wake_on_lan_tests)
    add_test(NAME nstu.wake_on_lan COMMAND nstu_wake_on_lan_tests)

    add_executable(nstu_file_distribution_tests file_distribution_tests.cpp)
    target_link_libraries(nstu_file_distribution_tests PRIVATE nstu_server_state)
    nstu_enable_warnings(nstu_file_distribution_tests)
    nstu_enable_test_assertions(nstu_file_distribution_tests)
    add_test(NAME nstu.file_distribution COMMAND nstu_file_distribution_tests)

    add_executable(nstu_exam_telemetry_journal_tests exam_telemetry_journal_tests.cpp)
    target_link_libraries(nstu_exam_telemetry_journal_tests PRIVATE nstu_server_state)
    nstu_enable_warnings(nstu_exam_telemetry_journal_tests)
    nstu_enable_test_assertions(nstu_exam_telemetry_journal_tests)
    add_test(NAME nstu.exam_telemetry_journal COMMAND nstu_exam_telemetry_journal_tests)

    add_executable(nstu_control_plane_tests control_plane_tests.cpp)
    target_link_libraries(nstu_control_plane_tests PRIVATE nstu_server_state)
    nstu_enable_warnings(nstu_control_plane_tests)
    nstu_enable_test_assertions(nstu_control_plane_tests)
    add_test(NAME nstu.control_plane COMMAND nstu_control_plane_tests)

    add_executable(nstu_control_plane_exam_auth_tests
        control_plane_exam_auth_tests.cpp)
    target_link_libraries(nstu_control_plane_exam_auth_tests PRIVATE
        nstu_server_state)
    nstu_enable_warnings(nstu_control_plane_exam_auth_tests)
    nstu_enable_test_assertions(nstu_control_plane_exam_auth_tests)
    add_test(NAME nstu.control_plane_exam_auth
        COMMAND nstu_control_plane_exam_auth_tests)

    add_executable(nstu_enrollment_transport_tests
        enrollment_transport_tests.cpp)
    target_link_libraries(nstu_enrollment_transport_tests PRIVATE
        nstu_server_state)
    nstu_enable_warnings(nstu_enrollment_transport_tests)
    nstu_enable_test_assertions(nstu_enrollment_transport_tests)
    add_test(NAME nstu.enrollment_transport
        COMMAND nstu_enrollment_transport_tests)

    add_executable(nstu_pairing_transport_tests
        pairing_transport_tests.cpp)
    target_link_libraries(nstu_pairing_transport_tests PRIVATE
        nstu_server_state)
    nstu_enable_warnings(nstu_pairing_transport_tests)
    nstu_enable_test_assertions(nstu_pairing_transport_tests)
    add_test(NAME nstu.pairing_transport
        COMMAND nstu_pairing_transport_tests)

    # Pure cohort/barrier logic; links the server lib only for its include path.
    add_executable(nstu_exam_start_barrier_tests exam_start_barrier_tests.cpp)
    target_link_libraries(nstu_exam_start_barrier_tests PRIVATE
        nstu_server_state)
    nstu_enable_warnings(nstu_exam_start_barrier_tests)
    nstu_enable_test_assertions(nstu_exam_start_barrier_tests)
    add_test(NAME nstu.exam_start_barrier
        COMMAND nstu_exam_start_barrier_tests)

    # Operator sign-in gate: constant-time hash check + lockout. Pure, so the
    # Windows KDF and DPAPI storage are not needed to test it.
    add_executable(nstu_operator_login_tests operator_login_tests.cpp)
    target_link_libraries(nstu_operator_login_tests PRIVATE nstu_server_state)
    nstu_enable_warnings(nstu_operator_login_tests)
    nstu_enable_test_assertions(nstu_operator_login_tests)
    add_test(NAME nstu.operator_login COMMAND nstu_operator_login_tests)

    add_executable(nstu_exam_grader_tests exam_grader_tests.cpp)
    target_link_libraries(nstu_exam_grader_tests PRIVATE nstu_server_state)
    nstu_enable_warnings(nstu_exam_grader_tests)
    nstu_enable_test_assertions(nstu_exam_grader_tests)
    add_test(NAME nstu.exam_grader COMMAND nstu_exam_grader_tests)
endif()

if(TARGET nstu_client_platform)
    add_executable(nstu_programming_outbox_tests programming_outbox_tests.cpp)
    target_link_libraries(nstu_programming_outbox_tests PRIVATE nstu_client_platform)
    nstu_enable_warnings(nstu_programming_outbox_tests)
    nstu_enable_test_assertions(nstu_programming_outbox_tests)
    add_test(NAME nstu.programming_outbox COMMAND nstu_programming_outbox_tests)
    add_executable(nstu_programming_host_tests programming_host_tests.cpp)
    target_link_libraries(nstu_programming_host_tests PRIVATE nstu_client_platform)
    nstu_enable_warnings(nstu_programming_host_tests)
    nstu_enable_test_assertions(nstu_programming_host_tests)
    add_test(NAME nstu.programming_host COMMAND nstu_programming_host_tests)
endif()

if(TARGET nstu_client_platform)
    add_executable(nstu_exam_bridge_tests exam_bridge_tests.cpp)
    target_link_libraries(nstu_exam_bridge_tests PRIVATE nstu_client_platform)
    nstu_enable_warnings(nstu_exam_bridge_tests)
    nstu_enable_test_assertions(nstu_exam_bridge_tests)
    add_test(NAME nstu.exam_bridge COMMAND nstu_exam_bridge_tests)

    add_executable(nstu_exam_host_protocol_tests
        exam_host_protocol_tests.cpp)
    target_link_libraries(nstu_exam_host_protocol_tests PRIVATE
        nstu_client_platform)
    nstu_enable_warnings(nstu_exam_host_protocol_tests)
    nstu_enable_test_assertions(nstu_exam_host_protocol_tests)
    add_test(NAME nstu.exam_host_protocol COMMAND nstu_exam_host_protocol_tests)

    add_executable(nstu_exam_telemetry_lifecycle_tests
        exam_telemetry_lifecycle_tests.cpp)
    target_link_libraries(nstu_exam_telemetry_lifecycle_tests PRIVATE
        nstu_client_platform)
    nstu_enable_warnings(nstu_exam_telemetry_lifecycle_tests)
    nstu_enable_test_assertions(nstu_exam_telemetry_lifecycle_tests)
    add_test(NAME nstu.exam_telemetry_lifecycle COMMAND nstu_exam_telemetry_lifecycle_tests)

    add_executable(nstu_exam_telemetry_service_tests
        exam_telemetry_service_tests.cpp)
    target_link_libraries(nstu_exam_telemetry_service_tests PRIVATE
        nstu_client_platform)
    nstu_enable_warnings(nstu_exam_telemetry_service_tests)
    nstu_enable_test_assertions(nstu_exam_telemetry_service_tests)
    add_test(NAME nstu.exam_telemetry_service COMMAND nstu_exam_telemetry_service_tests)

    add_executable(nstu_exam_telemetry_stop_reporting_tests
        exam_telemetry_stop_reporting_tests.cpp)
    target_link_libraries(nstu_exam_telemetry_stop_reporting_tests PRIVATE
        nstu_client_platform)
    nstu_enable_warnings(nstu_exam_telemetry_stop_reporting_tests)
    nstu_enable_test_assertions(nstu_exam_telemetry_stop_reporting_tests)
    add_test(NAME nstu.exam_telemetry_stop_reporting
        COMMAND nstu_exam_telemetry_stop_reporting_tests)

    add_executable(nstu_exam_telemetry_disconnect_reporting_tests
        exam_telemetry_disconnect_reporting_tests.cpp)
    target_link_libraries(nstu_exam_telemetry_disconnect_reporting_tests PRIVATE
        nstu_client_platform)
    nstu_enable_warnings(nstu_exam_telemetry_disconnect_reporting_tests)
    nstu_enable_test_assertions(nstu_exam_telemetry_disconnect_reporting_tests)
    add_test(NAME nstu.exam_telemetry_disconnect_reporting
        COMMAND nstu_exam_telemetry_disconnect_reporting_tests)

    add_executable(nstu_exam_telemetry_shutdown_close_reporting_tests
        exam_telemetry_shutdown_close_reporting_tests.cpp)
    target_link_libraries(nstu_exam_telemetry_shutdown_close_reporting_tests PRIVATE
        nstu_client_platform)
    nstu_enable_warnings(nstu_exam_telemetry_shutdown_close_reporting_tests)
    nstu_enable_test_assertions(nstu_exam_telemetry_shutdown_close_reporting_tests)
    add_test(NAME nstu.exam_telemetry_shutdown_close_reporting
        COMMAND nstu_exam_telemetry_shutdown_close_reporting_tests)

    add_executable(nstu_exam_telemetry_result_reporting_tests
        exam_telemetry_result_reporting_tests.cpp)
    target_link_libraries(nstu_exam_telemetry_result_reporting_tests PRIVATE
        nstu_client_platform)
    nstu_enable_warnings(nstu_exam_telemetry_result_reporting_tests)
    nstu_enable_test_assertions(nstu_exam_telemetry_result_reporting_tests)
    add_test(NAME nstu.exam_telemetry_result_reporting
        COMMAND nstu_exam_telemetry_result_reporting_tests)

    # Fail-safe exam network-lockdown policy; pure state machine over the WFP
    # allowlist config, no firewall touched.
    add_executable(nstu_exam_network_lockdown_tests
        exam_network_lockdown_tests.cpp)
    target_link_libraries(nstu_exam_network_lockdown_tests PRIVATE
        nstu_client_platform)
    nstu_enable_warnings(nstu_exam_network_lockdown_tests)
    nstu_enable_test_assertions(nstu_exam_network_lockdown_tests)
    add_test(NAME nstu.exam_network_lockdown
        COMMAND nstu_exam_network_lockdown_tests)

    # Exam network-lockdown controller: reconciliation loop, arm guards,
    # watchdog, and origin resolver against fake WFP seam (no real firewall touched).
    add_executable(nstu_exam_lockdown_controller_tests
        exam_lockdown_controller_tests.cpp)
    target_link_libraries(nstu_exam_lockdown_controller_tests PRIVATE
        nstu_client_platform)
    nstu_enable_warnings(nstu_exam_lockdown_controller_tests)
    nstu_enable_test_assertions(nstu_exam_lockdown_controller_tests)
    add_test(NAME nstu.exam_lockdown_controller
        COMMAND nstu_exam_lockdown_controller_tests)

    add_executable(nstu_wfp_allowlist_tests
        wfp_allowlist_tests.cpp)
    target_link_libraries(nstu_wfp_allowlist_tests PRIVATE
        nstu_client_platform)
    nstu_enable_warnings(nstu_wfp_allowlist_tests)
    nstu_enable_test_assertions(nstu_wfp_allowlist_tests)
    add_test(NAME nstu.wfp_allowlist
        COMMAND nstu_wfp_allowlist_tests)

    # Exam app-suppression policy; pure classifier with a built-in never-kill
    # floor, no real process touched.
    add_executable(nstu_exam_app_suppression_tests
        exam_app_suppression_tests.cpp)
    target_link_libraries(nstu_exam_app_suppression_tests PRIVATE
        nstu_client_platform)
    nstu_enable_warnings(nstu_exam_app_suppression_tests)
    nstu_enable_test_assertions(nstu_exam_app_suppression_tests)
    add_test(NAME nstu.exam_app_suppression
        COMMAND nstu_exam_app_suppression_tests)

    add_executable(nstu_client_freeze_tests client_freeze_tests.cpp)
    target_link_libraries(nstu_client_freeze_tests PRIVATE nstu_client_platform)
    nstu_enable_warnings(nstu_client_freeze_tests)
    nstu_enable_test_assertions(nstu_client_freeze_tests)
    add_test(NAME nstu.client_freeze COMMAND nstu_client_freeze_tests)

    add_executable(nstu_client_ipc_tests client_ipc_tests.cpp)
    target_link_libraries(nstu_client_ipc_tests PRIVATE nstu_client_platform)
    nstu_enable_warnings(nstu_client_ipc_tests)
    nstu_enable_test_assertions(nstu_client_ipc_tests)
    add_test(NAME nstu.client_ipc COMMAND nstu_client_ipc_tests)

    # The persisted-config codec lives in nstu_client_platform; DPAPI comes in
    # transitively via nstu_common, so this test needs no server state.
    add_executable(nstu_client_config_tests client_config_tests.cpp)
    target_link_libraries(nstu_client_config_tests PRIVATE nstu_client_platform)
    nstu_enable_warnings(nstu_client_config_tests)
    nstu_enable_test_assertions(nstu_client_config_tests)
    add_test(NAME nstu.client_config COMMAND nstu_client_config_tests)

    add_executable(nstu_stream_host_service_tests stream_host_service_tests.cpp)
    target_link_libraries(nstu_stream_host_service_tests PRIVATE nstu_client_platform)
    nstu_enable_warnings(nstu_stream_host_service_tests)
    nstu_enable_test_assertions(nstu_stream_host_service_tests)
    add_test(NAME nstu.stream_host_service COMMAND nstu_stream_host_service_tests)

    if(TARGET nstu_server_state)
        add_executable(nstu_client_control_tests client_control_tests.cpp)
        target_link_libraries(nstu_client_control_tests PRIVATE
            nstu_client_platform nstu_server_state)
        nstu_enable_warnings(nstu_client_control_tests)
        nstu_enable_test_assertions(nstu_client_control_tests)
        add_test(NAME nstu.client_control COMMAND nstu_client_control_tests)

        add_executable(nstu_client_pairing_tests client_pairing_tests.cpp)
        target_link_libraries(nstu_client_pairing_tests PRIVATE
            nstu_client_platform nstu_server_state)
        nstu_enable_warnings(nstu_client_pairing_tests)
        nstu_enable_test_assertions(nstu_client_pairing_tests)
        add_test(NAME nstu.client_pairing COMMAND nstu_client_pairing_tests)

        add_executable(nstu_ui_pairing_tests ui_pairing_tests.cpp)
        target_link_libraries(nstu_ui_pairing_tests PRIVATE
            nstu_client_platform nstu_server_state)
        nstu_enable_warnings(nstu_ui_pairing_tests)
        nstu_enable_test_assertions(nstu_ui_pairing_tests)
        add_test(NAME nstu.ui_pairing COMMAND nstu_ui_pairing_tests)

        add_executable(nstu_service_pairing_confirmation_tests
            service_pairing_confirmation_tests.cpp)
        target_link_libraries(nstu_service_pairing_confirmation_tests PRIVATE
            nstu_client_platform nstu_server_state)
        nstu_enable_warnings(nstu_service_pairing_confirmation_tests)
        nstu_enable_test_assertions(nstu_service_pairing_confirmation_tests)
        add_test(NAME nstu.service_pairing_confirmation
            COMMAND nstu_service_pairing_confirmation_tests)

        add_executable(nstu_exam_telemetry_integration_tests
            exam_telemetry_integration_tests.cpp)
        target_link_libraries(nstu_exam_telemetry_integration_tests PRIVATE
            nstu_client_platform nstu_server_state)
        nstu_enable_warnings(nstu_exam_telemetry_integration_tests)
        nstu_enable_test_assertions(nstu_exam_telemetry_integration_tests)
        add_test(NAME nstu.exam_telemetry_integration
            COMMAND nstu_exam_telemetry_integration_tests)
    endif()
endif()

if(TARGET nstu_video_probe)
    add_test(NAME nstu.video_capabilities COMMAND nstu_video_probe)

    add_executable(nstu_video_recovery_tests video_recovery_tests.cpp)
    target_link_libraries(nstu_video_recovery_tests PRIVATE nstu_video)
    nstu_enable_warnings(nstu_video_recovery_tests)
    nstu_enable_test_assertions(nstu_video_recovery_tests)
    add_test(NAME nstu.video_recovery COMMAND nstu_video_recovery_tests)
endif()
if(TARGET nstu_imgui)
    add_executable(nstu_interim_presentation_tests interim_presentation_tests.cpp)
    target_link_libraries(nstu_interim_presentation_tests PRIVATE nstu_imgui)
    if(MSVC)
        target_compile_options(nstu_interim_presentation_tests PRIVATE /utf-8)
    endif()
    nstu_enable_warnings(nstu_interim_presentation_tests)
    nstu_enable_test_assertions(nstu_interim_presentation_tests)
    add_test(NAME nstu.interim_presentation COMMAND nstu_interim_presentation_tests)
endif()

add_executable(nstu_focus_stream_observer_tests focus_stream_observer_tests.cpp)
target_compile_features(nstu_focus_stream_observer_tests PRIVATE cxx_std_20)
nstu_enable_warnings(nstu_focus_stream_observer_tests)
nstu_enable_test_assertions(nstu_focus_stream_observer_tests)
add_test(NAME nstu.focus_stream_observer COMMAND nstu_focus_stream_observer_tests)

if(TARGET nstu_server_state)
    add_executable(nstu_contest_room_server_tests contest_room_server_tests.cpp)
    target_link_libraries(nstu_contest_room_server_tests PRIVATE nstu_server_state)
    nstu_enable_warnings(nstu_contest_room_server_tests)
    nstu_enable_test_assertions(nstu_contest_room_server_tests)
    add_test(NAME nstu.contest_room_server COMMAND nstu_contest_room_server_tests)
endif()

if(WIN32)
    add_executable(nstu_checked_file_output_tests checked_file_output_tests.cpp)
    target_include_directories(nstu_checked_file_output_tests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/../server/include")
    target_compile_features(nstu_checked_file_output_tests PRIVATE cxx_std_20)
    target_link_libraries(nstu_checked_file_output_tests PRIVATE shell32 ole32)
    nstu_enable_warnings(nstu_checked_file_output_tests)
    nstu_enable_test_assertions(nstu_checked_file_output_tests)
    add_test(NAME nstu.checked_file_output COMMAND nstu_checked_file_output_tests)

    add_executable(nstu_ui_accessibility_provider_tests ui_accessibility_provider_tests.cpp)
    target_compile_features(nstu_ui_accessibility_provider_tests PRIVATE cxx_std_20)
    target_link_libraries(nstu_ui_accessibility_provider_tests PRIVATE uiautomationcore oleaut32 ole32 uuid)
    if(MSVC)
        target_compile_options(nstu_ui_accessibility_provider_tests PRIVATE /utf-8)
    endif()
    nstu_enable_warnings(nstu_ui_accessibility_provider_tests)
    nstu_enable_test_assertions(nstu_ui_accessibility_provider_tests)
    add_test(NAME nstu.ui_accessibility_provider COMMAND nstu_ui_accessibility_provider_tests)
    if(TARGET nstu-server)
        add_dependencies(nstu_ui_accessibility_provider_tests nstu-server)
        target_link_libraries(nstu_ui_accessibility_provider_tests PRIVATE nstu_server_state nstu_imgui)
        target_compile_definitions(nstu_ui_accessibility_provider_tests PRIVATE
            NSTU_UIA_PRODUCT_SERVER="$<TARGET_FILE:nstu-server>"
            NSTU_UIA_CONTEST_PRODUCER=1)
        if(TARGET nstu_client_platform)
            target_compile_definitions(nstu_ui_accessibility_provider_tests PRIVATE NSTU_SERVER_HAS_EXAM_INSPECTOR=1)
        endif()
        add_test(NAME nstu.ui_accessibility_product COMMAND nstu_ui_accessibility_provider_tests --product)
        set_tests_properties(nstu.ui_accessibility_product PROPERTIES RUN_SERIAL TRUE TIMEOUT 60)
    endif()
endif()

if(TARGET nstu_server_state AND TARGET nstu_imgui)
    add_executable(nstu_contest_room_presentation_tests contest_room_presentation_tests.cpp)
    target_link_libraries(nstu_contest_room_presentation_tests PRIVATE nstu_server_state nstu_imgui uiautomationcore)
    target_compile_definitions(nstu_contest_room_presentation_tests PRIVATE NSTU_SERVER_HAS_EXAM_INSPECTOR=1)
    nstu_enable_warnings(nstu_contest_room_presentation_tests)
    nstu_enable_test_assertions(nstu_contest_room_presentation_tests)
    add_test(NAME nstu.contest_room_presentation COMMAND nstu_contest_room_presentation_tests)
endif()

if(TARGET nstu_client_platform)
    add_executable(nstu_contest_room_views_tests contest_room_views_tests.cpp)
    target_link_libraries(nstu_contest_room_views_tests PRIVATE nstu_client_platform)
    nstu_enable_warnings(nstu_contest_room_views_tests)
    nstu_enable_test_assertions(nstu_contest_room_views_tests)
    add_test(NAME nstu.contest_room_views COMMAND nstu_contest_room_views_tests)
endif()

if(TARGET nstu_client_platform AND TARGET nstu_server_state)
    add_executable(nstu_contest_student_session_tests contest_student_session_tests.cpp)
    target_link_libraries(nstu_contest_student_session_tests PRIVATE nstu_client_platform nstu_server_state)
    nstu_enable_warnings(nstu_contest_student_session_tests)
    nstu_enable_test_assertions(nstu_contest_student_session_tests)
    add_test(NAME nstu.contest_student_session COMMAND nstu_contest_student_session_tests)

    add_executable(nstu_classroom_workflow_e2e_tests classroom_workflow_e2e_tests.cpp)
    target_link_libraries(nstu_classroom_workflow_e2e_tests PRIVATE nstu_client_platform nstu_server_state)
    if(MSVC)
        target_compile_options(nstu_classroom_workflow_e2e_tests PRIVATE /utf-8)
    endif()
    nstu_enable_warnings(nstu_classroom_workflow_e2e_tests)
    nstu_enable_test_assertions(nstu_classroom_workflow_e2e_tests)
    add_test(NAME nstu.classroom_workflow_e2e COMMAND nstu_classroom_workflow_e2e_tests)
endif()
