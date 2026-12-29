# Test parity with upstream

This file maps every upstream test (sedsnet 11.0.0, commit `6b8f12a`) to
its C++ port, so the port is verified as thoroughly as upstream verifies
itself. Covered: each `#[test]` fn in `src/**` (inline `mod tests`,
`src/tests/**`, `*_tests.rs`), in `sedsnet_macros/`, and in the
integration test crates under `tests/` (including `tests/rust-system-test/`),
plus the Python tests where they test library behaviour reachable through
the C API (see the end of this file).

1502 upstream Rust tests: 1485 ported, 17 not ported (each with
its reason below).

## Where the ports live

| upstream | C++ | executable | builds |
| --- | --- | --- | --- |
| `#[cfg(test)]` tests that need no Router and no test-only hooks | `tests/unit/*.cpp` | `sedsnet_unit_tests` (shipped library) | every configuration |
| `#[cfg(test)]` Router/Relay tests (`src/tests/**`, `src/router/**`) | `tests/router/*.cpp` | `sedsnet_router_tests` | host (std) |
| `#[cfg(test)]` C API tests (`src/c_api/**`) | `tests/capi/*.cpp` | `sedsnet_capi_tests` | host (std) |
| integration tests `tests/*.rs`, `tests/rust-system-test/**` | `tests/integration/*.cpp` | `sedsnet_integration_tests` (shipped library) | every configuration |
| integration tests with a `#[global_allocator]` | `tests/alloc/<name>_test.cpp`, `tests/alloc/<name>/` | one `sedsnet_alloc_<name>` each, replacing `operator new`/`delete` as upstream replaces the allocator | every configuration |
| `tests/test_c_identity_abi.py` | `tests/abi/identity_abi.c` | `sedsnet_identity_abi_{normal,short}` | every configuration |

The router and C API executables link `sedsnet_testhooks`, a second build of
the library with `SEDSNET_TEST_HOOKS=1`, which adds the test-only hooks
upstream compiles under `#[cfg(test)]`; the shipped library never has them.
Each C++ test is named after its upstream fn in CamelCase
(`fn relay_drops_stale_acks` -> `RelayDropsStaleAcks`), its file starts
with `// Port of upstream <path>`, upstream `#[ignore]` becomes a
`DISABLED_` prefix, and upstream feature gates become the same
`SEDSNET_FEATURE_*` conditions. Tests left out carry a
`// Not ported: <fn> -- <reason>` comment next to their siblings.

This file is generated from the two source trees by matching those names
and comments (`docs/test_parity/manual.json` holds the few entries with no
C++ home): after porting or renaming tests, run
`python3 docs/test_parity/generate.py <upstream checkout>`, which also
prints any upstream test it cannot map. Do not edit it by hand.

## Upstream Rust tests by file

### `sedsnet_macros/src/schema_identity.rs`

| upstream test | C++ port |
| --- | --- |
| `application_names_have_no_reserved_meaning` | `tests/unit/schema_identity_test.cpp:SchemaIdentity.ApplicationNamesHaveNoReservedMeaning` |
| `only_exact_protocol_identities_are_reserved` | `tests/unit/schema_identity_test.cpp:SchemaIdentity.OnlyExactProtocolIdentitiesAreReserved` |

### `sedsnet_macros/src/tests.rs`

| upstream test | C++ port |
| --- | --- |
| `merge_ipc_overlay_appends_valid_entries` | not ported: tests the `sedsnet_macros` proc macro's compile-time schema merge; the port has no proc macros |
| `merge_ipc_overlay_coerces_overlay_endpoints_to_link_local` | not ported: tests the `sedsnet_macros` proc macro's compile-time schema merge; the port has no proc macros |
| `normalize_base_schema_forces_non_link_local_endpoints` | not ported: tests the `sedsnet_macros` proc macro's compile-time schema merge; the port has no proc macros |
| `normalize_base_schema_upgrades_legacy_broadcast_mode_never` | not ported: tests the `sedsnet_macros` proc macro's compile-time schema merge; the port has no proc macros |
| `merge_ipc_overlay_rejects_endpoint_collisions` | not ported: tests the `sedsnet_macros` proc macro's compile-time schema merge; the port has no proc macros |
| `merge_ipc_overlay_rejects_type_name_collisions` | not ported: tests the `sedsnet_macros` proc macro's compile-time schema merge; the port has no proc macros |

### `src/admission_fairness.rs`

| upstream test | C++ port |
| --- | --- |
| `bounded_queues_replace_dominant_producer_before_another_peers_only_report` | `tests/unit/admission_fairness_test.cpp:AdmissionFairness.BoundedQueuesReplaceDominantProducerBeforeAnotherPeersOnlyReport` |
| `protected_and_frozen_packets_never_become_bulk_victims` | `tests/unit/admission_fairness_test.cpp:AdmissionFairness.ProtectedAndFrozenPacketsNeverBecomeBulkVictims` |
| `unknown_large_membership_does_not_guess_an_eviction_victim` | `tests/unit/admission_fairness_test.cpp:AdmissionFairness.UnknownLargeMembershipDoesNotGuessAnEvictionVictim` |
| `largest_backlog_yields_without_sacrificing_another_peers_only_report` | `tests/unit/admission_fairness_test.cpp:AdmissionFairness.LargestBacklogYieldsWithoutSacrificingAnotherPeersOnlyReport` |

### `src/c_api.rs`

| upstream test | C++ port |
| --- | --- |
| `caller_storage_contract_rejects_null_misaligned_and_oversized_arrays` | `tests/capi/core_test.cpp:CApiCoreStats.CallerStorageContractRejectsNullMisalignedAndOversizedArrays` |

### `src/c_api/fec.rs`

| upstream test | C++ port |
| --- | --- |
| `c_codec_round_trip_and_side_settings` | `tests/capi/core_test.cpp:CApiCoreFec.CCodecRoundTripAndSideSettings` |
| `c_isr_path_rebuilds_a_lost_frame` | `tests/capi/core_test.cpp:CApiCoreFec.CIsrPathRebuildsALostFrame` |

### `src/c_api/tests.rs`

| upstream test | C++ port |
| --- | --- |
| `latest_value_setters_validate_handles_sides_and_disable` | `tests/capi/router_relay_combined_test.cpp:CApiRouterRelay.LatestValueSettersValidateHandlesSidesAndDisable` |
| `fixed_unsigned_bytes_preserve_all_bits_through_queue_and_wire` | `tests/capi/core_test.cpp:CApiCoreLogging.FixedUnsignedBytesPreserveAllBitsThroughQueueAndWire` |
| `c_side_backpressure_retains_router_packet_until_transport_accepts` | `tests/capi/router_lifecycle_test.cpp:CApiRouter.CSideBackpressureRetainsRouterPacketUntilTransportAccepts` |
| `c_side_backpressure_retains_relay_packet_until_transport_accepts` | `tests/capi/relay_lifecycle_test.cpp:CApiRelay.CSideBackpressureRetainsRelayPacketUntilTransportAccepts` |
| `side_callback_permanent_errors_are_not_backpressure` | `tests/unit/c_api_core_test.cpp:CApiCoreHelpers.SideCallbackPermanentErrorsAreNotBackpressure`<br>`tests/unit/capi_router_helpers_test.cpp:CApiRouterHelpers.SideCallbackPermanentErrorsAreNotBackpressure` |
| `packet_view_preserves_fields_across_endpoint_storage_boundary` | `tests/unit/capi_router_helpers_test.cpp:CApiRouterHelpers.PacketViewPreservesFieldsAcrossEndpointStorageBoundary` |
| `zstd_workspace_c_functions_build_without_compact_bundle` | `tests/capi/core_test.cpp:CApiCoreBatch.ZstdWorkspaceCFunctionsBuildWithoutCompactBundle` |

### `src/c_api/tests/config.rs`

| upstream test | C++ port |
| --- | --- |
| `router_c_abi_rejects_reserved_discovery_endpoint_handler` | `tests/capi/router_lifecycle_test.cpp:CApiRouter.RejectsReservedDiscoveryEndpointHandler` |
| `router_c_abi_rejects_reserved_timesync_endpoint_handler` | `tests/capi/router_lifecycle_test.cpp:CApiRouter.RejectsReservedTimesyncEndpointHandler` |
| `c_abi_router_and_relay_accept_runtime_memory_limits` | `tests/capi/router_relay_combined_test.cpp:CApiRouterRelay.CAbiRouterAndRelayAcceptRuntimeMemoryLimits` |
| `c_abi_runtime_tuning_config_roundtrips_current_values` | `tests/capi/core_test.cpp:CApiCoreRuntime.TuningConfigRoundtripsCurrentValues` |
| `c_abi_runtime_device_identifier_roundtrips` | `tests/capi/core_test.cpp:CApiCoreRuntime.DeviceIdentifierRoundtrips` |
| `c_abi_dtype_info_allows_metadata_only_lookup_for_endpoint_types` | `tests/unit/c_api_core_test.cpp:CApiCoreSchema.DtypeInfoAllowsMetadataOnlyLookupForEndpointTypes` |
| `router_c_abi_managed_variable_cache_roundtrips_packed_value` | `tests/capi/router_managed_test.cpp:CApiRouterManaged.CacheRoundtripsPackedValue` |

### `src/c_api/tests/discovery_routes.rs`

| upstream test | C++ port |
| --- | --- |
| `router_c_abi_can_announce_and_poll_discovery` | `tests/capi/relay_routes_test.cpp:CApiRelayRoutes.CanAnnounceAndPollDiscovery` |
| `router_c_abi_queued_packed_ingress_retries_side_tx_and_relays` | `tests/capi/router_routes_test.cpp:CApiRouterRoutes.QueuedPackedIngressRetriesSideTxAndRelays` |
| `router_c_abi_remove_side_stops_discovery_tx` | `tests/capi/relay_routes_test.cpp:CApiRelayRoutes.RemoveSideStopsDiscoveryTx` |
| `relay_c_abi_remove_side_stops_discovery_tx` | `tests/capi/router_routes_test.cpp:CApiRouterRoutes.RemoveSideStopsDiscoveryTx` |
| `router_c_abi_runtime_routes_can_limit_local_tx_to_one_side` | `tests/capi/router_routes_test.cpp:CApiRouterRoutes.RuntimeRoutesCanLimitLocalTxToOneSide` |
| `router_c_abi_weighted_route_mode_splits_local_tx` | `tests/capi/router_routes_test.cpp:CApiRouterRoutes.WeightedRouteModeSplitsLocalTx` |
| `router_c_abi_typed_routes_can_target_selected_sides` | `tests/capi/relay_routes_test.cpp:CApiRelayRoutes.TypedRoutesCanTargetSelectedSides` |
| `router_c_abi_periodic_runs_discovery_and_queue_processing` | `tests/capi/relay_routes_test.cpp:CApiRelayRoutes.PeriodicRunsDiscoveryAndQueueProcessing` |
| `relay_c_abi_can_announce_and_poll_discovery` | `tests/capi/router_routes_test.cpp:CApiRouterRoutes.CanAnnounceAndPollDiscovery` |
| `relay_c_abi_periodic_runs_discovery_and_queue_processing` | `tests/capi/router_routes_test.cpp:CApiRouterRoutes.PeriodicRunsDiscoveryAndQueueProcessing` |
| `relay_c_abi_runtime_routes_can_limit_discovery_to_one_side` | `tests/capi/relay_routes_test.cpp:CApiRelayRoutes.RuntimeRoutesCanLimitDiscoveryToOneSide` |
| `relay_c_abi_typed_routes_can_target_selected_sides` | `tests/capi/router_routes_test.cpp:CApiRouterRoutes.TypedRoutesCanTargetSelectedSides` |

### `src/c_api/tests/logging_topology.rs`

| upstream test | C++ port |
| --- | --- |
| `typed_native_logging_keeps_bytes_padding_unaligned_inputs_and_queue_ownership` | `tests/capi/core_test.cpp:CApiCoreLogging.TypedNativeLoggingKeepsBytesPaddingUnalignedInputsAndQueueOwnership` |
| `c_abi_queue_counters_validate_buffers_and_keep_output_bounds` | `tests/capi/core_test.cpp:CApiCoreStats.CAbiQueueCountersValidateBuffersAndKeepOutputBounds` |
| `c_abi_sender_id_setters_update_exported_topology` | `tests/capi/router_relay_combined_test.cpp:CApiRouterRelay.CAbiSenderIdSettersUpdateExportedTopology` |

### `src/c_api/tests/stats_profiles.rs`

| upstream test | C++ port |
| --- | --- |
| `router_c_abi_runtime_stats_json_has_expected_schema` | `tests/capi/core_test.cpp:CApiCoreStats.RouterCAbiRuntimeStatsJsonHasExpectedSchema` |
| `router_c_abi_packed_profile_sets_compact_side_options` | `tests/capi/core_test.cpp:CApiCoreStats.RouterCAbiPackedProfileSetsCompactSideOptions` |
| `router_c_abi_profile_callback_preserves_priority_through_chunks` | `tests/capi/router_routes_test.cpp:CApiRouterRoutes.RouterCAbiProfileCallbackPreservesPriorityThroughChunks` |
| `relay_c_abi_runtime_stats_json_has_expected_schema` | `tests/capi/relay_stats_test.cpp:CApiRelayStats.RelayCAbiRuntimeStatsJsonHasExpectedSchema` |
| `relay_c_abi_packed_profile_sets_compact_side_options` | `tests/capi/relay_stats_test.cpp:CApiRelayStats.RelayCAbiPackedProfileSetsCompactSideOptions` |
| `c_abi_memory_counters_validate_buffers_and_keep_output_bounds` | `tests/capi/core_test.cpp:CApiCoreStats.CAbiMemoryCountersValidateBuffersAndKeepOutputBounds` |
| `c_abi_link_estimates_and_destination_paths` | `tests/capi/router_relay_combined_test.cpp:CApiRouterRelay.CAbiLinkEstimatesAndDestinationPaths` |
| `destination_paths_json_rows_have_every_field` | `tests/unit/c_api_core_test.cpp:CApiCoreJson.DestinationPathsJsonRowsHaveEveryField` |

### `src/config/generic_schema_identity_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `macro_resolver_is_generated_from_the_same_authority` | not ported: it compares the sedsnet_macros proc-macro mirror of schema_identity.rs with the original; the C++ port has a single copy (src/schema_identity.hpp), so there is nothing to compare. |
| `arbitrary_names_can_preserve_explicit_legacy_ids_in_all_json_loaders` | `tests/unit/config_test.cpp:GenericSchemaIdentity.ArbitraryNamesCanPreserveExplicitLegacyIdsInAllJsonLoaders` |
| `protocol_metadata_cannot_be_overridden_by_remote_schema` | `tests/unit/config_test.cpp:GenericSchemaIdentity.ProtocolMetadataCannotBeOverriddenByRemoteSchema` |
| `configured_duplicate_rows_are_rejected_even_when_identical` | `tests/unit/config_test.cpp:GenericSchemaIdentity.ConfiguredDuplicateRowsAreRejectedEvenWhenIdentical` |
| `explicit_collision_and_reserved_id_fail_atomically` | `tests/unit/config_test.cpp:GenericSchemaIdentity.ExplicitCollisionAndReservedIdFailAtomically` |

### `src/config/memory_regression_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `runtime_schema_storage_is_owned_and_reclaimable` | `tests/unit/config_test.cpp:SchemaMemoryRegression.RuntimeSchemaStorageIsOwnedAndReclaimable` |
| `streaming_schema_budget_failure_rolls_back_every_entry` | `tests/unit/config_test.cpp:SchemaMemoryRegression.StreamingSchemaBudgetFailureRollsBackEveryEntry` |
| `streaming_schema_parse_failure_rolls_back_prior_chunks` | `tests/unit/config_test.cpp:SchemaMemoryRegression.StreamingSchemaParseFailureRollsBackPriorChunks` |
| `streaming_schema_loads_through_single_byte_reads` | `tests/unit/config_test.cpp:SchemaMemoryRegression.StreamingSchemaLoadsThroughSingleByteReads` |

### `src/crc32.rs`

| upstream test | C++ port |
| --- | --- |
| `crc32_parameters_match_ieee_check_value` | `tests/unit/crc32_test.cpp:Crc32.ParametersMatchIeeeCheckValue` |
| `installed_reference_crc_matches_software_on_boundaries_and_random_buffers` | `tests/unit/crc32_test.cpp:Crc32.InstalledReferenceCrcMatchesSoftwareOnBoundariesAndRandomBuffers` |
| `frames_built_and_verified_through_the_hook_interoperate_with_software` | `tests/unit/wire_format_test.cpp:Crc32Hook.FramesBuiltAndVerifiedThroughTheHookInteroperateWithSoftware` |

### `src/crypto.rs`

| upstream test | C++ port |
| --- | --- |
| `rust_encryption_roundtrips_without_c_callbacks` | `tests/unit/crypto_test.cpp:Crypto.RustEncryptionRoundtripsWithoutCCallbacks` |
| `software_keys_rotate_remove_and_reject_short_keys` | `tests/unit/crypto_test.cpp:Crypto.SoftwareKeysRotateRemoveAndRejectShortKeys` |
| `managed_credentials_verify_and_reject_tamper_or_expiry` | `tests/unit/crypto_test.cpp:Crypto.ManagedCredentialsVerifyAndRejectTamperOrExpiry` |

### `src/diag_text.rs`

| upstream test | C++ port |
| --- | --- |
| `integers` | `tests/unit/diag_text_test.cpp:DiagText.Integers` |
| `error_text` | `tests/unit/diag_text_test.cpp:DiagText.ErrorText` |

### `src/discovery/bounded_decode_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `schema_delta_owns_only_changed_definitions_and_validates_the_whole_payload` | `tests/unit/discovery_test.cpp:DiscoveryBoundedDecode.SchemaDeltaOwnsOnlyChangedDefinitionsAndValidatesTheWholePayload` |
| `schema_delta_retains_unknown_endpoints_and_runtime_types` | `tests/unit/discovery_test.cpp:DiscoveryBoundedDecode.SchemaDeltaRetainsUnknownEndpointsAndRuntimeTypes` |
| `borrowed_address_requires_complete_counts_strings_and_link_contract` | `tests/unit/discovery_test.cpp:DiscoveryBoundedDecode.BorrowedAddressRequiresCompleteCountsStringsAndLinkContract` |
| `equivalent_schema_definitions_are_detected_without_owned_decode` | `tests/unit/discovery_test.cpp:DiscoveryBoundedDecode.EquivalentSchemaDefinitionsAreDetectedWithoutOwnedDecode` |
| `reused_ids_with_changed_schema_are_not_treated_as_known` | `tests/unit/discovery_test.cpp:DiscoveryBoundedDecode.ReusedIdsWithChangedSchemaAreNotTreatedAsKnown` |
| `unknown_managed_variable_ids_survive_discovery_before_schema_merge` | `tests/unit/discovery_test.cpp:DiscoveryBoundedDecode.UnknownManagedVariableIdsSurviveDiscoveryBeforeSchemaMerge` |
| `corrupt_timesync_count_is_rejected_without_reserving` | `tests/unit/discovery_test.cpp:DiscoveryBoundedDecode.CorruptTimesyncCountIsRejectedWithoutReserving` |
| `corrupt_topology_count_is_rejected_without_reserving` | `tests/unit/discovery_test.cpp:DiscoveryBoundedDecode.CorruptTopologyCountIsRejectedWithoutReserving` |
| `corrupt_schema_counts_are_rejected_without_reserving` | `tests/unit/discovery_test.cpp:DiscoveryBoundedDecode.CorruptSchemaCountsAreRejectedWithoutReserving` |
| `borrowed_topology_comparison_requires_exact_unchanged_semantics` | `tests/unit/discovery_test.cpp:DiscoveryBoundedDecode.BorrowedTopologyComparisonRequiresExactUnchangedSemantics` |

### `src/endpoint_list.rs`

| upstream test | C++ port |
| --- | --- |
| `sorts_and_dedups_inline_and_spilled_lists` | `tests/unit/small_payload_test.cpp:EndpointList.SortsAndDedupsInlineAndSpilledLists` |
| `collected_keeps_order_and_duplicates` | `tests/unit/small_payload_test.cpp:EndpointList.CollectedKeepsOrderAndDuplicates` |

### `src/fec/tests.rs`

| upstream test | C++ port |
| --- | --- |
| `xor_parity_recovers_one_loss_of_variable_length_frames` | `tests/unit/fec_test.cpp:Fec.XorParityRecoversOneLossOfVariableLengthFrames` |
| `too_many_losses_recover_nothing_wrong` | `tests/unit/fec_test.cpp:Fec.TooManyLossesRecoverNothingWrong` |
| `partial_blocks_flush_and_repairs_are_crc_checked` | `tests/unit/fec_test.cpp:Fec.PartialBlocksFlushAndRepairsAreCrcChecked` |
| `split_repairs_fit_the_link_and_recover` | `tests/unit/fec_test.cpp:Fec.SplitRepairsFitTheLinkAndRecover` |
| `repeated_and_reordered_pieces_are_harmless` | `tests/unit/fec_test.cpp:Fec.RepeatedAndReorderedPiecesAreHarmless` |
| `repair_overhead_matches_format` | `tests/unit/fec_test.cpp:Fec.RepairOverheadMatchesFormat` |
| `adaptive_policy_has_hysteresis` | `tests/unit/fec_test.cpp:Fec.AdaptivePolicyHasHysteresis` |
| `adaptive_sender_probes_while_off` | `tests/unit/fec_test.cpp:Fec.AdaptiveSenderProbesWhileOff` |
| `receiver_measures_the_senders_loss` | `tests/unit/fec_test.cpp:Fec.ReceiverMeasuresTheSendersLoss` |
| `window_follows_the_senders_block` | `tests/unit/fec_test.cpp:Fec.WindowFollowsTheSendersBlock` |
| `encoder_counts_what_it_sends` | `tests/unit/fec_test.cpp:Fec.EncoderCountsWhatItSends` |
| `cauchy_rows_are_mds_for_all_small_patterns` | `tests/unit/fec_test.cpp:FecReedSolomon.CauchyRowsAreMdsForAllSmallPatterns` |
| `every_square_submatrix_up_to_4_is_invertible` | `tests/unit/fec_test.cpp:FecReedSolomon.EverySquareSubmatrixUpTo4IsInvertible` |
| `rs_recovers_up_to_r_losses_in_any_pattern` | `tests/unit/fec_test.cpp:FecReedSolomon.RsRecoversUpToRLossesInAnyPattern` |
| `rs_split_repairs_recover_two_losses` | `tests/unit/fec_test.cpp:FecReedSolomon.RsSplitRepairsRecoverTwoLosses` |
| `row_zero_alone_is_xor_parity` | `tests/unit/fec_test.cpp:FecReedSolomon.RowZeroAloneIsXorParity` |
| `adaptive_sender_adds_a_repair_at_high_loss` | `tests/unit/fec_test.cpp:FecReedSolomon.AdaptiveSenderAddsARepairAtHighLoss` |
| `auto_parameters_fit_the_link` | `tests/unit/fec_test.cpp:Fec.AutoParametersFitTheLink` |
| `block_that_started_before_the_receiver_is_not_a_loss_sample` | `tests/unit/fec_test.cpp:Fec.BlockThatStartedBeforeTheReceiverIsNotALossSample` |
| `recent_loss_estimate_rises_within_a_few_blocks` | `tests/unit/fec_test.cpp:Fec.RecentLossEstimateRisesWithinAFewBlocks` |

### `src/packet/accounting_cost_equivalence.rs`

| upstream test | C++ port |
| --- | --- |
| `canonical_packet_cost_preserves_actual_inline_heap_formula_and_wire` | `tests/unit/wire_format_test.cpp:PacketAccounting.CanonicalPacketCostPreservesActualInlineHeapFormulaAndWire` |
| `canonical_managed_cost_reads_metadata_without_pin_or_arena_change` | `tests/unit/wire_format_test.cpp:PacketAccounting.CanonicalManagedCostReadsMetadataWithoutPinOrArenaChange` |

### `src/packet_store.rs`

| upstream test | C++ port |
| --- | --- |
| `arena_pressure_does_not_prevent_retained_work_from_draining` | `tests/unit/packet_store_test.cpp:PacketStore.ArenaPressureDoesNotPreventRetainedWorkFromDraining` |
| `reused_source_address_cannot_alias_different_content` | `tests/unit/packet_store_test.cpp:PacketStore.ReusedSourceAddressCannotAliasDifferentContent` |

### `src/payload_codec.rs`

| upstream test | C++ port |
| --- | --- |
| `all_peers_unknown_and_incarnation_leases` | `tests/unit/payload_codec_test.cpp:PayloadCodec.AllPeersUnknownAndIncarnationLeases` |
| `unknown_ingress_revokes_without_allocating` | `tests/unit/payload_codec_test.cpp:PayloadCodec.UnknownIngressRevokesWithoutAllocating` |
| `live_data_renews_trust_without_schema_refresh` | `tests/unit/payload_codec_test.cpp:PayloadCodec.LiveDataRenewsTrustWithoutSchemaRefresh` |
| `colliding_numeric_ids_never_alias_distinct_names` | `tests/unit/payload_codec_test.cpp:PayloadCodec.CollidingNumericIdsNeverAliasDistinctNames` |
| `repeated_unchanged_summary_does_not_invalidate_tx` | `tests/unit/payload_codec_test.cpp:PayloadCodec.RepeatedUnchangedSummaryDoesNotInvalidateTx` |
| `budget_eviction_cannot_forget_a_live_legacy_receiver_into_codec_permission` | `tests/unit/payload_codec_test.cpp:PayloadCodec.BudgetEvictionCannotForgetALiveLegacyReceiverIntoCodecPermission` |
| `codec_ledger_profile` (`#[ignore]`) | `tests/unit/payload_codec_test.cpp:PayloadCodec.DISABLED_CodecLedgerProfile` |

### `src/queue/arena_queue_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `parking_releases_slice_pins_and_fixed_queue_clones_keep_capacity` | `tests/unit/queue_test.cpp:QueueArena.ParkingReleasesSlicePinsAndFixedQueueClonesKeepCapacity` |

### `src/queue/fair_selector_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `custom_reclamation_cannot_override_priority_or_remove_invalid_indices` | `tests/unit/queue_test.cpp:QueueFairSelector.CustomReclamationCannotOverridePriorityOrRemoveInvalidIndices` |

### `src/queue/growth_ratio_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `integer_ratio_matches_float_clamp_and_truncation` | `tests/unit/queue_test.cpp:QueueGrowthRatio.IntegerRatioMatchesFloatClampAndTruncation` |

### `src/queue/growth_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `refused_growth_reuses_storage_without_evicting_protected_acks` | `tests/unit/queue_test.cpp:QueueGrowth.RefusedGrowthReusesStorageWithoutEvictingProtectedAcks` |
| `refused_fifo_growth_remains_bounded_and_recovers` | `tests/unit/queue_test.cpp:QueueGrowth.RefusedFifoGrowthRemainsBoundedAndRecovers` |

### `src/queue/startup_admission_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `compact_startup_ring_respects_fragmented_heap_admission` | `tests/unit/queue_test.cpp:QueueStartupAdmission.CompactStartupRingRespectsFragmentedHeapAdmission` |
| `denied_startup_storage_rejects_fifo_and_priority_without_growth` | `tests/unit/queue_test.cpp:QueueStartupAdmission.DeniedStartupStorageRejectsFifoAndPriorityWithoutGrowth` |

### `src/queue/tests.rs`

| upstream test | C++ port |
| --- | --- |
| `refused_control_band_does_not_block_available_general_capacity` | `tests/unit/queue_test.cpp:Queue.RefusedControlBandDoesNotBlockAvailableGeneralCapacity` |
| `refused_general_band_does_not_block_available_control_reserve` | `tests/unit/queue_test.cpp:Queue.RefusedGeneralBandDoesNotBlockAvailableControlReserve` |
| `selected_admission_parks_a_compact_payload_only_once` | `tests/unit/queue_test.cpp:Queue.SelectedAdmissionParksACompactPayloadOnlyOnce` |
| `equal_priority_append_classifies_constant_work_under_backlog` | `tests/unit/queue_test.cpp:Queue.EqualPriorityAppendClassifiesConstantWorkUnderBacklog` |
| `middle_priority_insertion_avoids_a_linear_backlog_scan` | `tests/unit/queue_test.cpp:Queue.MiddlePriorityInsertionAvoidsALinearBacklogScan` |
| `priority_band_boundaries_preserve_fifo_after_ring_wrap` | `tests/unit/queue_test.cpp:Queue.PriorityBandBoundariesPreserveFifoAfterRingWrap` |
| `prioritized_queue_preserves_fifo_within_same_priority` | `tests/unit/queue_test.cpp:Queue.PrioritizedQueuePreservesFifoWithinSamePriority` |
| `prioritized_queue_evicts_the_lowest_priority_item` | `tests/unit/queue_test.cpp:Queue.PrioritizedQueueEvictsTheLowestPriorityItem` |
| `every_lower_priority_band_gets_a_turn_before_rotation_wraps` | `tests/unit/queue_test.cpp:Queue.EveryLowerPriorityBandGetsATurnBeforeRotationWraps` |
| `band_rotation_preserves_fifo_and_skips_deferred_items` | `tests/unit/queue_test.cpp:Queue.BandRotationPreservesFifoAndSkipsDeferredItems` |
| `sustained_receipts_and_bulk_cannot_starve_managed_updates_between_them` | `tests/unit/queue_test.cpp:Queue.SustainedReceiptsAndBulkCannotStarveManagedUpdatesBetweenThem` |
| `prioritized_queue_eventually_services_waiting_low_priority_item` | `tests/unit/queue_test.cpp:Queue.PrioritizedQueueEventuallyServicesWaitingLowPriorityItem` |
| `one_x_growth_keeps_startup_capacity_and_evicts` | `tests/unit/queue_test.cpp:Queue.OneXGrowthKeepsStartupCapacityAndEvicts` |
| `prioritized_queue_drops_lower_priority_when_saturated` | `tests/unit/queue_test.cpp:Queue.PrioritizedQueueDropsLowerPriorityWhenSaturated` |
| `saturated_control_queue_never_replaces_an_equal_priority_update` | `tests/unit/queue_test.cpp:Queue.SaturatedControlQueueNeverReplacesAnEqualPriorityUpdate` |
| `bounded_queue_never_exceeds_element_cap_or_capacity` | `tests/unit/queue_test.cpp:Queue.BoundedQueueNeverExceedsElementCapOrCapacity` |
| `bounded_queue_never_exceeds_byte_budget_under_eviction` | `tests/unit/queue_test.cpp:Queue.BoundedQueueNeverExceedsByteBudgetUnderEviction` |

### `src/router/completion.rs`

| upstream test | C++ port |
| --- | --- |
| `checked_serial_never_wraps_or_reuses_on_exhaustion` | `tests/router/reliable_completion_test.cpp:ReliableCompletion.CheckedSerialNeverWrapsOrReusesOnExhaustion` |
| `opaque_writes_have_no_pruning_or_drain_history` | `tests/router/reliable_completion_test.cpp:ReliableCompletion.OpaqueWritesHaveNoPruningOrDrainHistory` |
| `atomic_group_never_starts_prefix_before_retired_or_unadmitted_follower` | `tests/router/reliable_completion_test.cpp:ReliableCompletion.AtomicGroupNeverStartsPrefixBeforeRetiredOrUnadmittedFollower` |
| `group_rejects_duplicates_and_other_transport_instances` | `tests/router/reliable_completion_test.cpp:ReliableCompletion.GroupRejectsDuplicatesAndOtherTransportInstances` |
| `admission_after_final_receipt_cutoff_before_scan_is_retained` | `tests/router/reliable_completion_test.cpp:ReliableCompletion.AdmissionAfterFinalReceiptCutoffBeforeScanIsRetained` |
| `bounded_pending_drop_releases_once_and_drain_history_is_idempotent` | `tests/router/reliable_completion_test.cpp:ReliableCompletion.BoundedPendingDropReleasesOnceAndDrainHistoryIsIdempotent` |
| `same_bytes_new_logical_send_and_old_generation_drain_are_not_retry_evidence` | `tests/router/reliable_completion_test.cpp:ReliableCompletion.SameBytesNewLogicalSendAndOldGenerationDrainAreNotRetryEvidence` |
| `changed_contract_or_encoded_bytes_never_match_completion` | `tests/router/reliable_completion_test.cpp:ReliableCompletion.ChangedContractOrEncodedBytesNeverMatchCompletion` |

### `src/router/hop_timeout_causal_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `actual_ordered_hop_healthy` | `tests/router/reliable_hop_timeout_causal_test.cpp:ReliableHopTimeoutCausal.ActualOrderedHopHealthy` |
| `actual_ordered_hop_recoverable_loss` | `tests/router/reliable_hop_timeout_causal_test.cpp:ReliableHopTimeoutCausal.ActualOrderedHopRecoverableLoss` |
| `actual_ordered_hop_cold_exhaustion` | `tests/router/reliable_hop_timeout_causal_test.cpp:ReliableHopTimeoutCausal.ActualOrderedHopColdExhaustion` |
| `actual_ordered_hop_warm_exhaustion` | `tests/router/reliable_hop_timeout_causal_test.cpp:ReliableHopTimeoutCausal.ActualOrderedHopWarmExhaustion` |

### `src/router/latest/tests/canonical_catalog.rs`

| upstream test | C++ port |
| --- | --- |
| `canonical_catalog_chunks_do_not_block_independent_latest_reports` | `tests/router/sidefx_latest_canonical_catalog_test.cpp:SidefxLatestCanonicalCatalog.canonical_catalog_chunks_do_not_block_independent_latest_reports` |
| `schema_service_keeps_two_five_hz_flows_fresh_under_finite_capacity` | `tests/router/sidefx_latest_canonical_catalog_test.cpp:SidefxLatestCanonicalCatalog.schema_service_keeps_two_five_hz_flows_fresh_under_finite_capacity` |
| `canonical_stream_proof_retains_unknown_and_stateful_first_refusals` | `tests/router/sidefx_latest_canonical_catalog_test.cpp:SidefxLatestCanonicalCatalog.canonical_stream_proof_retains_unknown_and_stateful_first_refusals` |
| `fair_and_priority_pressure_never_evict_opt_in_encoded_history` | `tests/router/sidefx_latest_canonical_catalog_test.cpp:SidefxLatestCanonicalCatalog.fair_and_priority_pressure_never_evict_opt_in_encoded_history` |
| `submillisecond_refusal_defers_fresh_encoding_without_blocking_sd_controls_or_other_sides` | `tests/router/sidefx_latest_canonical_catalog_test.cpp:SidefxLatestCanonicalCatalog.submillisecond_refusal_defers_fresh_encoding_without_blocking_sd_controls_or_other_sides` |
| `millisecond_refusal_defers_fresh_encoding_without_blocking_sd_controls_or_other_sides` | `tests/router/sidefx_latest_canonical_catalog_test.cpp:SidefxLatestCanonicalCatalog.millisecond_refusal_defers_fresh_encoding_without_blocking_sd_controls_or_other_sides` |
| `invalid_packed_payload_cannot_displace_a_valid_pending_sample` | `tests/router/sidefx_latest_canonical_catalog_test.cpp:SidefxLatestCanonicalCatalog.invalid_packed_payload_cannot_displace_a_valid_pending_sample` |

### `src/router/latest/tests/cursor_and_control.rs`

| upstream test | C++ port |
| --- | --- |
| `scoped_packet_ids_match_public_and_wire_identity` | `tests/router/sidefx_latest_cursor_and_control_test.cpp:SidefxLatestCursorAndControl.scoped_packet_ids_match_public_and_wire_identity` |
| `cursor_latest_provenance_survives_retry_but_not_new_owner_or_expiry` | `tests/router/sidefx_latest_cursor_and_control_test.cpp:SidefxLatestCursorAndControl.cursor_latest_provenance_survives_retry_but_not_new_owner_or_expiry` |
| `saturated_cursor_selection_and_scoped_ids_never_retain_arena_pins` | `tests/router/sidefx_latest_cursor_and_control_test.cpp:SidefxLatestCursorAndControl.saturated_cursor_selection_and_scoped_ids_never_retain_arena_pins` |
| `protected_fragmented_control_before_large_fresh_retains_all_owned_bytes` | `tests/router/sidefx_latest_cursor_and_control_test.cpp:SidefxLatestCursorAndControl.protected_fragmented_control_before_large_fresh_retains_all_owned_bytes` |
| `protected_fragmented_control_after_large_fresh_retains_all_owned_bytes` | `tests/router/sidefx_latest_cursor_and_control_test.cpp:SidefxLatestCursorAndControl.protected_fragmented_control_after_large_fresh_retains_all_owned_bytes` |
| `reentrant_rebind_cannot_resurrect_an_old_cursor_service_classification` | `tests/router/sidefx_latest_cursor_and_control_test.cpp:SidefxLatestCursorAndControl.reentrant_rebind_cannot_resurrect_an_old_cursor_service_classification` |

### `src/router/latest/tests/eviction_policy.rs`

| upstream test | C++ port |
| --- | --- |
| `disabled_is_lossless_enabled_keeps_newest_in_same_fifo_slot` | `tests/router/sidefx_latest_eviction_policy_test.cpp:SidefxLatestEvictionPolicy.disabled_is_lossless_enabled_keeps_newest_in_same_fifo_slot` |
| `flow_is_source_type_and_endpoint_multiset_and_selected_side_only` | `tests/router/sidefx_latest_eviction_policy_test.cpp:SidefxLatestEvictionPolicy.flow_is_source_type_and_endpoint_multiset_and_selected_side_only` |
| `attempted_retry_partial_and_priority_owners_are_never_replaced` | `tests/router/sidefx_latest_eviction_policy_test.cpp:SidefxLatestEvictionPolicy.attempted_retry_partial_and_priority_owners_are_never_replaced` |
| `queue_budget_failure_never_evicts_the_previously_accepted_sample` | `tests/router/sidefx_latest_eviction_policy_test.cpp:SidefxLatestEvictionPolicy.queue_budget_failure_never_evicts_the_previously_accepted_sample` |
| `discovery_ack_and_ordered_schema_never_enter_latest_policy` | `tests/router/sidefx_latest_eviction_policy_test.cpp:SidefxLatestEvictionPolicy.discovery_ack_and_ordered_schema_never_enter_latest_policy` |
| `shared_budget_failure_retains_old_sample_and_exact_accounting` | `tests/router/sidefx_latest_eviction_policy_test.cpp:SidefxLatestEvictionPolicy.shared_budget_failure_retains_old_sample_and_exact_accounting` |
| `reliable_managed_frozen_and_internal_owners_are_excluded` | `tests/router/sidefx_latest_eviction_policy_test.cpp:SidefxLatestEvictionPolicy.reliable_managed_frozen_and_internal_owners_are_excluded` |
| `actual_transport_refusal_keeps_attempted_owner_beside_newest_pending` | `tests/router/sidefx_latest_eviction_policy_test.cpp:SidefxLatestEvictionPolicy.actual_transport_refusal_keeps_attempted_owner_beside_newest_pending` |
| `partial_sdt_owner_resumes_exactly_while_pending_coalesces_and_control_passes` | `tests/router/sidefx_latest_eviction_policy_test.cpp:SidefxLatestEvictionPolicy.partial_sdt_owner_resumes_exactly_while_pending_coalesces_and_control_passes` |

### `src/router/latest/tests/fragmented_reports.rs`

| upstream test | C++ port |
| --- | --- |
| `startup_optin_fixed_time_late_fragmented_fresh_report_keeps_all_originals` | `tests/router/sidefx_latest_fragmented_reports_test.cpp:SidefxLatestFragmentedReports.startup_optin_fixed_time_late_fragmented_fresh_report_keeps_all_originals` |
| `partially_admitted_report_with_three_catalogs_keeps_cursor_ownership` | `tests/router/sidefx_latest_fragmented_reports_test.cpp:SidefxLatestFragmentedReports.partially_admitted_report_with_three_catalogs_keeps_cursor_ownership` |

### `src/router/latest/tests/report_pressure.rs`

| upstream test | C++ port |
| --- | --- |
| `partially_admitted_large_report_finishes_before_canonical_turns_resume` | `tests/router/sidefx_latest_report_pressure_test.cpp:SidefxLatestReportPressure.partially_admitted_large_report_finishes_before_canonical_turns_resume` |
| `queued_dispatch_snapshot_cannot_pick_up_a_later_policy_generation` | `tests/router/sidefx_latest_report_pressure_test.cpp:SidefxLatestReportPressure.queued_dispatch_snapshot_cannot_pick_up_a_later_policy_generation` |
| `egress_transition_and_service_sequence_exhaustion_fail_closed_without_owner_loss` | `tests/router/sidefx_latest_report_pressure_test.cpp:SidefxLatestReportPressure.egress_transition_and_service_sequence_exhaustion_fail_closed_without_owner_loss` |
| `five_concurrent_catalogs_retain_all_owners_under_fresh_report_pressure` | `tests/router/sidefx_latest_report_pressure_test.cpp:SidefxLatestReportPressure.five_concurrent_catalogs_retain_all_owners_under_fresh_report_pressure` |
| `late_fragmented_fresh_report_survives_four_existing_catalog_prefixes` | `tests/router/sidefx_latest_report_pressure_test.cpp:SidefxLatestReportPressure.late_fragmented_fresh_report_survives_four_existing_catalog_prefixes` |

### `src/router/latest/tests/turn_credit.rs`

| upstream test | C++ port |
| --- | --- |
| `setting_and_retry_hint_are_independent_and_remove_clears_policy` | `tests/router/sidefx_latest_turn_credit_test.cpp:SidefxLatestTurnCredit.setting_and_retry_hint_are_independent_and_remove_clears_policy` |
| `direct_routing_defers_radio_encoding_but_preserves_sd_every_sample` | `tests/router/sidefx_latest_turn_credit_test.cpp:SidefxLatestTurnCredit.direct_routing_defers_radio_encoding_but_preserves_sd_every_sample` |
| `earned_bytes_require_the_exact_successful_dispatch_reservation` | `tests/router/sidefx_latest_turn_credit_test.cpp:SidefxLatestTurnCredit.earned_bytes_require_the_exact_successful_dispatch_reservation` |
| `nested_control_and_rebinding_cannot_consume_the_outer_credit` | `tests/router/sidefx_latest_turn_credit_test.cpp:SidefxLatestTurnCredit.nested_control_and_rebinding_cannot_consume_the_outer_credit` |
| `large_side_ids_never_alias_an_encoded_latest_service_side` | `tests/router/sidefx_latest_turn_credit_test.cpp:SidefxLatestTurnCredit.large_side_ids_never_alias_an_encoded_latest_service_side` |
| `turn_flag_space_and_deferred_owner_are_stable_without_payload_or_queue_growth` | `tests/router/sidefx_latest_turn_credit_test.cpp:SidefxLatestTurnCredit.turn_flag_space_and_deferred_owner_are_stable_without_payload_or_queue_growth` |
| `compact_turn_metadata_scans_never_pin_or_duplicate_the_catalog_payload` | `tests/router/sidefx_latest_turn_credit_test.cpp:SidefxLatestTurnCredit.compact_turn_metadata_scans_never_pin_or_duplicate_the_catalog_payload` |
| `actual_hop_reliable_and_force_all_schema_paths_preserve_their_encoding_and_ack_owner` | `tests/router/sidefx_latest_turn_credit_test.cpp:SidefxLatestTurnCredit.actual_hop_reliable_and_force_all_schema_paths_preserve_their_encoding_and_ack_owner` |

### `src/router/prepared_managed/tests.rs`

| upstream test | C++ port |
| --- | --- |
| `managed_batch_first_value_all_five_atomic_original_owners_no_clock_or_callback` | `tests/router/p2p_prepared_managed_test.cpp:P2pPreparedManaged.FirstValueAllFiveAtomicOriginalOwnersNoClockOrCallback` |
| `managed_batch_core_schema_busy_and_last_item_capacity_leave_everything_unowned` | `tests/router/p2p_prepared_managed_test.cpp:P2pPreparedManaged.CoreSchemaBusyAndLastItemCapacityLeaveEverythingUnowned` |
| `managed_batch_real_pending_packet_and_unknown_packed_fence_whole_batch` | `tests/router/p2p_prepared_managed_test.cpp:P2pPreparedManaged.RealPendingPacketAndUnknownPackedFenceWholeBatch` |
| `managed_batch_cache_rebase_preserves_ids_time_and_initial_age_anchor` | `tests/router/p2p_prepared_managed_test.cpp:P2pPreparedManaged.CacheRebasePreservesIdsTimeAndInitialAgeAnchor` |
| `managed_batch_registration_permission_aba_terminal_even_after_restore` | `tests/router/p2p_prepared_managed_test.cpp:P2pPreparedManaged.RegistrationPermissionAbaTerminalEvenAfterRestore` |
| `managed_batch_same_source_older_refuses_whole_equal_time_allowed_and_duplicate_type_refused` | `tests/router/p2p_prepared_managed_test.cpp:P2pPreparedManaged.SameSourceOlderRefusesWholeEqualTimeAllowedAndDuplicateTypeRefused` |
| `managed_batch_epoch_exhaustion_changes_nothing_and_legacy_services_continue` | `tests/router/p2p_prepared_managed_test.cpp:P2pPreparedManaged.EpochExhaustionChangesNothingAndLegacyServicesContinue` |
| `managed_batch_old_payload_retired_only_after_prepared_owner_outside_guard` | `tests/router/p2p_prepared_managed_test.cpp:P2pPreparedManaged.OldPayloadRetiredOnlyAfterPreparedOwnerOutsideGuard` |
| `managed_batch_wrong_router_and_relay_cannot_originate` | `tests/router/p2p_prepared_managed_test.cpp:P2pPreparedManaged.WrongRouterAndRelayCannotOriginate` |
| `managed_batch_actual_schema_change_refuses_all_and_discovery_dirty_deferred` | `tests/router/p2p_prepared_managed_test.cpp:P2pPreparedManaged.ActualSchemaChangeRefusesAllAndDiscoveryDirtyDeferred` |
| `managed_batch_p2p_and_registration_exhaustion_preflight_no_partial_cache` | `tests/router/p2p_prepared_managed_test.cpp:P2pPreparedManaged.P2pAndRegistrationExhaustionPreflightNoPartialCache` |
| `managed_batch_active_unknown_owner_and_aged_original_refuse_without_new_identity` | `tests/router/p2p_prepared_managed_test.cpp:P2pPreparedManaged.ActiveUnknownOwnerAndAgedOriginalRefuseWithoutNewIdentity` |
| `managed_batch_exact_duplicate_preserves_upstream_and_local_callback_suppression` | `tests/router/p2p_prepared_managed_test.cpp:P2pPreparedManaged.ExactDuplicatePreservesUpstreamAndLocalCallbackSuppression` |
| `managed_batch_actual_get_refresh_returns_original_committed_packet` | `tests/router/p2p_prepared_managed_test.cpp:P2pPreparedManaged.ActualGetRefreshReturnsOriginalCommittedPacket` |
| `managed_batch_preparation_budget_and_type_size_receipt` | `tests/router/p2p_prepared_managed_test.cpp:P2pPreparedManaged.PreparationBudgetAndTypeSizeReceipt` |
| `managed_batch_discovery_outage_matches_existing_bounded_cadence` | `tests/router/p2p_prepared_managed_test.cpp:P2pPreparedManaged.DiscoveryOutageMatchesExistingBoundedCadence` |
| `managed_batch_single_discovery_refusal_retains_existing_retry_work` | `tests/router/p2p_prepared_managed_test.cpp:P2pPreparedManaged.SingleDiscoveryRefusalRetainsExistingRetryWork` |
| `managed_batch_age_delayed_ordinary_drain_refreshes_observation_not_original_or_owner` | `tests/router/p2p_prepared_managed_test.cpp:P2pPreparedManaged.AgeDelayedOrdinaryDrainRefreshesObservationNotOriginalOrOwner` |
| `managed_batch_age_same_id_broadcast_and_ingress_duplicates_keep_source_time` | `tests/router/p2p_prepared_managed_test.cpp:P2pPreparedManaged.AgeSameIdBroadcastAndIngressDuplicatesKeepSourceTime` |
| `managed_batch_age_fresh_observation_does_not_renew_caller_deadline_or_bypass_pending_stop` | `tests/router/p2p_prepared_managed_test.cpp:P2pPreparedManaged.AgeFreshObservationDoesNotRenewCallerDeadlineOrBypassPendingStop` |

### `src/router/prepared_p2p/tests/controls.rs`

| upstream test | C++ port |
| --- | --- |
| `prepared_p2p_wire_sequence_and_stream_id_wrap_keep_revision_identity` | `tests/router/p2p_prepared_p2p_controls_test.cpp:PreparedP2pControls.WireSequenceAndStreamIdWrapKeepRevisionIdentity` |
| `prepared_p2p_all_controls_busy_leave_live_session_sequence_and_buffers` | `tests/router/p2p_prepared_p2p_controls_test.cpp:PreparedP2pControls.AllControlsBusyLeaveLiveSessionSequenceAndBuffers` |
| `prepared_p2p_rejected_peer_controls_do_not_revoke_prepared_owner` | `tests/router/p2p_prepared_p2p_controls_test.cpp:PreparedP2pControls.RejectedPeerControlsDoNotRevokePreparedOwner` |
| `prepared_p2p_invalid_synack_is_inert_but_identical_valid_retry_is_progress` | `tests/router/p2p_prepared_p2p_controls_test.cpp:PreparedP2pControls.InvalidSynackIsInertButIdenticalValidRetryIsProgress` |
| `prepared_p2p_inconsistent_packet_name_and_address_never_touch_session` | `tests/router/p2p_prepared_p2p_controls_test.cpp:PreparedP2pControls.InconsistentPacketNameAndAddressNeverTouchSession` |
| `prepared_p2p_zero_source_synack_cannot_establish_unknown_peer` | `tests/router/p2p_prepared_p2p_controls_test.cpp:PreparedP2pControls.ZeroSourceSynackCannotEstablishUnknownPeer` |
| `prepared_p2p_nested_budget_overflow_refuses_open_data_fin_rst_without_any_transfer` | `tests/router/p2p_prepared_p2p_controls_test.cpp:PreparedP2pControls.NestedBudgetOverflowRefusesOpenDataFinRstWithoutAnyTransfer` |
| `prepared_p2p_direct_router_prepares_and_admits_without_fixture_schema_initialization` | `tests/router/p2p_prepared_p2p_controls_test.cpp:PreparedP2pControls.DirectRouterPreparesAndAdmitsWithoutFixtureSchemaInitialization` |

### `src/router/prepared_p2p/tests/lifecycle.rs`

| upstream test | C++ port |
| --- | --- |
| `prepared_p2p_preparation_is_protocol_inert_and_drop_does_not_open` | `tests/router/p2p_prepared_p2p_lifecycle_test.cpp:PreparedP2pLifecycle.PreparationIsProtocolInertAndDropDoesNotOpen` |
| `prepared_p2p_held_core_returns_busy_without_late_retention` | `tests/router/p2p_prepared_p2p_lifecycle_test.cpp:PreparedP2pLifecycle.HeldCoreReturnsBusyWithoutLateRetention` |
| `prepared_p2p_held_schema_returns_busy_without_session_or_sequence` | `tests/router/p2p_prepared_p2p_lifecycle_test.cpp:PreparedP2pLifecycle.HeldSchemaReturnsBusyWithoutSessionOrSequence` |
| `prepared_p2p_loopback_callbacks_run_only_on_worker_full_lifecycle` | `tests/router/p2p_prepared_p2p_lifecycle_test.cpp:PreparedP2pLifecycle.LoopbackCallbacksRunOnlyOnWorkerFullLifecycle` |
| `prepared_p2p_router_revision_and_counter_exhaustion_do_not_aba` | `tests/router/p2p_prepared_p2p_lifecycle_test.cpp:PreparedP2pLifecycle.RouterRevisionAndCounterExhaustionDoNotAba` |
| `prepared_p2p_relay_role_refuses_before_core_wait` | `tests/router/p2p_prepared_p2p_lifecycle_test.cpp:PreparedP2pLifecycle.RelayRoleRefusesBeforeCoreWait` |
| `prepared_p2p_refresh_syn_data_capacity_is_atomic_and_frozen` | `tests/router/p2p_prepared_p2p_lifecycle_test.cpp:PreparedP2pLifecycle.RefreshSynDataCapacityIsAtomicAndFrozen` |
| `prepared_p2p_actual_packed_two_router_and_legacy_races` | `tests/router/p2p_prepared_p2p_lifecycle_test.cpp:PreparedP2pLifecycle.ActualPackedTwoRouterAndLegacyRaces` |
| `prepared_p2p_guarded_budget_matches_existing_complete_accounting` | `tests/router/p2p_prepared_p2p_lifecycle_test.cpp:PreparedP2pLifecycle.GuardedBudgetMatchesExistingCompleteAccounting` |
| `prepared_p2p_schema_change_is_stale_without_protocol_effect` | `tests/router/p2p_prepared_p2p_lifecycle_test.cpp:PreparedP2pLifecycle.SchemaChangeIsStaleWithoutProtocolEffect` |
| `prepared_p2p_concurrent_preparations_have_one_atomic_winner` | `tests/router/p2p_prepared_p2p_lifecycle_test.cpp:PreparedP2pLifecycle.ConcurrentPreparationsHaveOneAtomicWinner` |
| `prepared_p2p_actual_incoming_handshake_rejects_old_pair_then_fresh_send_works` | `tests/router/p2p_prepared_p2p_lifecycle_test.cpp:PreparedP2pLifecycle.ActualIncomingHandshakeRejectsOldPairThenFreshSendWorks` |

### `src/router/prepared_queue/tests.rs`

| upstream test | C++ port |
| --- | --- |
| `atomic_queue_old_separate_query_causal_retains_both_after_interleaving` | `tests/router/p2p_prepared_queue_test.cpp:PreparedQueue.AtomicQueueOldSeparateQueryCausalRetainsBothAfterInterleaving` |
| `atomic_queue_same_interleaving_blocks_and_preserves_original` | `tests/router/p2p_prepared_queue_test.cpp:PreparedQueue.AtomicQueueSameInterleavingBlocksAndPreservesOriginal` |
| `atomic_queue_core_and_schema_busy_preserve_packet_without_waiting` | `tests/router/p2p_prepared_queue_test.cpp:PreparedQueue.AtomicQueueCoreAndSchemaBusyPreservePacketWithoutWaiting` |
| `atomic_queue_capacity_overflow_and_stale_preserve_existing_owners` | `tests/router/p2p_prepared_queue_test.cpp:PreparedQueue.AtomicQueueCapacityOverflowAndStalePreserveExistingOwners` |
| `atomic_queue_saturated_nested_budget_matches_ordinary_then_refuses_overflow` | `tests/router/p2p_prepared_queue_test.cpp:PreparedQueue.AtomicQueueSaturatedNestedBudgetMatchesOrdinaryThenRefusesOverflow` |
| `atomic_queue_pending_active_unknown_packed_replay_and_owner_matrix` | `tests/router/p2p_prepared_queue_test.cpp:PreparedQueue.AtomicQueuePendingActiveUnknownPackedReplayAndOwnerMatrix` |
| `atomic_queue_schema_classification_matches_legacy_managed_and_ordered_tail` | `tests/router/p2p_prepared_queue_test.cpp:PreparedQueue.AtomicQueueSchemaClassificationMatchesLegacyManagedAndOrderedTail` |
| `atomic_queue_role_failure_returns_exact_packet_and_wrong_router_is_stale` | `tests/router/p2p_prepared_queue_test.cpp:PreparedQueue.AtomicQueueRoleFailureReturnsExactPacketAndWrongRouterIsStale` |
| `atomic_queue_actual_worker_preserves_packet_and_never_runs_callback_or_clock_in_commit` | `tests/router/p2p_prepared_queue_test.cpp:PreparedQueue.AtomicQueueActualWorkerPreservesPacketAndNeverRunsCallbackOrClockInCommit` |
| `atomic_queue_small_frozen_and_targeted_untracked_match_legacy` | `tests/router/p2p_prepared_queue_test.cpp:PreparedQueue.AtomicQueueSmallFrozenAndTargetedUntrackedMatchLegacy` |
| `atomic_queue_physical_slot_refusal_does_not_evict_prior_owner` | `tests/router/p2p_prepared_queue_test.cpp:PreparedQueue.AtomicQueuePhysicalSlotRefusalDoesNotEvictPriorOwner` |
| `atomic_queue_actual_two_router_packed_delivery_preserves_nonce_and_original_utc` | `tests/router/p2p_prepared_queue_test.cpp:PreparedQueue.AtomicQueueActualTwoRouterPackedDeliveryPreservesNonceAndOriginalUtc` |
| `atomic_queue_actual_schema_mutation_refuses_without_rebuilding_original` | `tests/router/p2p_prepared_queue_test.cpp:PreparedQueue.AtomicQueueActualSchemaMutationRefusesWithoutRebuildingOriginal` |
| `atomic_queue_mixed_priority_queue_bytes_refuse_without_evicting_original` | `tests/router/p2p_prepared_queue_test.cpp:PreparedQueue.AtomicQueueMixedPriorityQueueBytesRefuseWithoutEvictingOriginal` |
| `atomic_queue_missing_schema_prepare_error_returns_original_packet` | `tests/router/p2p_prepared_queue_test.cpp:PreparedQueue.AtomicQueueMissingSchemaPrepareErrorReturnsOriginalPacket` |
| `atomic_queue_compact_actual_parking_and_pressure_fallback_retain_identity` | `tests/router/p2p_prepared_queue_test.cpp:PreparedQueue.AtomicQueueCompactActualParkingAndPressureFallbackRetainIdentity` |
| `atomic_queue_nested_side_sum_overflow_is_conservative_capacity` | `tests/router/p2p_prepared_queue_test.cpp:PreparedQueue.AtomicQueueNestedSideSumOverflowIsConservativeCapacity` |
| `atomic_queue_concurrent_same_type_inspection_and_retention_have_one_winner` | `tests/router/p2p_prepared_queue_test.cpp:PreparedQueue.AtomicQueueConcurrentSameTypeInspectionAndRetentionHaveOneWinner` |

### `src/router/published_p2p_tuple_causal.rs`

| upstream test | C++ port |
| --- | --- |
| `published_p2p_tuple_binding_control` | `tests/router/p2p_published_tuple_causal_test.cpp:PublishedP2pTupleCausal.TupleBindingControl` |

### `src/router/replay_window.rs`

| upstream test | C++ port |
| --- | --- |
| `same_epoch_restart_is_recognised_by_timestamp` | `tests/router/reliable_replay_window_test.cpp:ReliableReplayWindow.SameEpochRestartIsRecognisedByTimestamp` |
| `duplicates_late_copies_and_reordering` | `tests/router/reliable_replay_window_test.cpp:ReliableReplayWindow.DuplicatesLateCopiesAndReordering` |
| `large_jumps_clear_the_window` | `tests/router/reliable_replay_window_test.cpp:ReliableReplayWindow.LargeJumpsClearTheWindow` |
| `every_shift_keeps_marks_exact` | `tests/router/reliable_replay_window_test.cpp:ReliableReplayWindow.EveryShiftKeepsMarksExact` |
| `sequence_wraparound` | `tests/router/reliable_replay_window_test.cpp:ReliableReplayWindow.SequenceWraparound` |
| `restart_with_new_epoch_and_stale_old_epoch` | `tests/router/reliable_replay_window_test.cpp:ReliableReplayWindow.RestartWithNewEpochAndStaleOldEpoch` |
| `forgotten_source_is_relearned_only_after_idle` | `tests/router/reliable_replay_window_test.cpp:ReliableReplayWindow.ForgottenSourceIsRelearnedOnlyAfterIdle` |
| `forget_reaccepts_a_failed_frame` | `tests/router/reliable_replay_window_test.cpp:ReliableReplayWindow.ForgetReacceptsAFailedFrame` |

### `src/router/side_stats.rs`

| upstream test | C++ port |
| --- | --- |
| `bytes_per_second_matches_the_128_bit_formula` | `tests/router/sidefx_stats_test.cpp:SidefxStats.bytes_per_second_matches_the_128_bit_formula` |

### `src/router/targeted_packet.rs`

| upstream test | C++ port |
| --- | --- |
| `identical_existing_targets_without_inline_shape_remain_unchanged` | `tests/router/rx_targeted_packet_test.cpp:RxTargetedPacket.IdenticalExistingTargetsWithoutInlineShapeRemainUnchanged` |

### `src/router/topology_binding_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `topology_binding_provisional_early_data_then_synack_binds_zero_and_never_rebinds` | `tests/router/routing_topology_binding_test.cpp:RoutingTopologyBinding.ProvisionalEarlyDataThenSynackBindsZeroAndNeverRebinds` |
| `topology_binding_provisional_mismatches_are_inert_and_known_book_constrains_first_ack` | `tests/router/routing_topology_binding_test.cpp:RoutingTopologyBinding.ProvisionalMismatchesAreInertAndKnownBookConstrainsFirstAck` |
| `topology_binding_stale_assigned_target_never_becomes_provisional_before_allocation` | `tests/router/routing_topology_binding_test.cpp:RoutingTopologyBinding.StaleAssignedTargetNeverBecomesProvisionalBeforeAllocation` |
| `topology_binding_compact_alias_accepts_only_current_unique_topology_name` | `tests/router/routing_topology_binding_test.cpp:RoutingTopologyBinding.CompactAliasAcceptsOnlyCurrentUniqueTopologyName` |
| `compact_p2p_framing_round_trips_and_keeps_streams_apart_from_datagrams` | `tests/router/routing_topology_binding_test.cpp:RoutingTopologyBinding.CompactP2pFramingRoundTripsAndKeepsStreamsApartFromDatagrams` |

### `src/schema_identity.rs`

| upstream test | C++ port |
| --- | --- |
| `application_names_have_no_reserved_meaning` | `tests/unit/schema_identity_test.cpp:SchemaIdentity.ApplicationNamesHaveNoReservedMeaning` |
| `only_exact_protocol_identities_are_reserved` | `tests/unit/schema_identity_test.cpp:SchemaIdentity.OnlyExactProtocolIdentitiesAreReserved` |

### `src/shared_bytes.rs`

| upstream test | C++ port |
| --- | --- |
| `queue_inspection_releases_its_pin_and_preserves_existing_consumer_pins` | `tests/unit/packet_store_test.cpp:PacketStore.QueueInspectionReleasesItsPinAndPreservesExistingConsumerPins` |

### `src/side_transport/chunk_slot_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `forty_reordered_fragments_reuse_one_bounded_descriptor_buffer` | `tests/unit/side_transport_test.cpp:SideTransportChunkSlot.FortyReorderedFragmentsReuseOneBoundedDescriptorBuffer` |
| `only_newly_accepted_fragments_extend_assembly_lifetime` | `tests/unit/side_transport_test.cpp:SideTransportChunkSlot.OnlyNewlyAcceptedFragmentsExtendAssemblyLifetime` |
| `descriptor_admission_precedes_payload_allocation_and_invalid_indices_are_rejected` | `tests/unit/side_transport_test.cpp:SideTransportChunkSlot.DescriptorAdmissionPrecedesPayloadAllocationAndInvalidIndicesAreRejected` |

### `src/side_transport/expiry_chunk_cache_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `chunk_expiry_keeps_exact_boundary_and_future_clock_entries` | `tests/unit/side_transport_test.cpp:SideTransportExpiryChunkCache.ChunkExpiryKeepsExactBoundaryAndFutureClockEntries` |
| `chunk_expiry_matches_retention_model_for_every_four_entry_subset` | `tests/unit/side_transport_test.cpp:SideTransportExpiryChunkCache.ChunkExpiryMatchesRetentionModelForEveryFourEntrySubset` |
| `chunk_expiry_releases_full_cost_after_small_payload_cache_saturates` | `tests/unit/side_transport_test.cpp:SideTransportExpiryChunkCache.ChunkExpiryReleasesFullCostAfterSmallPayloadCacheSaturates` |

### `src/side_transport/incremental_chunk_cache_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `large_assemblies_keep_exact_cost_after_small_cache_saturates` | `tests/unit/side_transport_test.cpp:SideTransportIncrementalChunkCache.LargeAssembliesKeepExactCostAfterSmallCacheSaturates` |
| `duplicate_does_not_allocate_or_change_cached_cost` | `tests/unit/side_transport_test.cpp:SideTransportIncrementalChunkCache.DuplicateDoesNotAllocateOrChangeCachedCost` |

### `src/side_transport/streamed_chunk_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `cursor_history_classification_never_weakens_a_retained_owner` | `tests/unit/side_transport_test.cpp:SideTransportStreamedChunk.CursorHistoryClassificationNeverWeakensARetainedOwner` |
| `lazy_chunks_recheck_fragmentation_and_resume_without_skipping` | `tests/unit/side_transport_test.cpp:SideTransportStreamedChunk.LazyChunksRecheckFragmentationAndResumeWithoutSkipping` |
| `chunk_position_round_trips_and_stays_as_short_as_two_fields` | `tests/unit/side_transport_test.cpp:SideTransportStreamedChunk.ChunkPositionRoundTripsAndStaysAsShortAsTwoFields` |
| `streamed_chunks_match_canonical_frame_and_stop_on_callback_error` | `tests/unit/side_transport_test.cpp:SideTransportStreamedChunk.StreamedChunksMatchCanonicalFrameAndStopOnCallbackError` |

### `src/side_transport/template_codec_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `full_frames_round_trip_and_every_byte_is_checked` | `tests/unit/side_transport_test.cpp:SideTransportTemplateCodec.FullFramesRoundTripAndEveryByteIsChecked` |
| `compact_frames_rebuild_exactly_and_damage_is_detected` | `tests/unit/side_transport_test.cpp:SideTransportTemplateCodec.CompactFramesRebuildExactlyAndDamageIsDetected` |

### `src/side_transport/template_storage_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `immutable_template_metadata_stays_small_in_both_packet_store_modes` | `tests/unit/side_transport_test.cpp:SideTransportTemplateStorage.ImmutableTemplateMetadataStaysSmallInBothPacketStoreModes` |
| `clones_share_the_header` | `tests/unit/side_transport_test.cpp:SideTransportTemplateStorage.ClonesShareTheHeader` |

### `src/small_map.rs`

| upstream test | C++ port |
| --- | --- |
| `randomized_btree_equivalence` | not ported: the port has no `SmallMap`; PORTING.md maps `OrdMap`/`OrdSet` to `std::map`/`std::set`, so the test would compare `std::map` with itself |
| `entry_laziness_key_retention_and_borrow` | not ported: the port has no `SmallMap`; PORTING.md maps `OrdMap`/`OrdSet` to `std::map`/`std::set` |
| `no_value_leaks` | not ported: the port has no `SmallMap`; PORTING.md maps `OrdMap`/`OrdSet` to `std::map`/`std::set` |

### `src/small_payload.rs`

| upstream test | C++ port |
| --- | --- |
| `altered_inline_length_cannot_expose_uninitialized_bytes` | not ported: a #[should_panic] guard against Rust `MaybeUninit` reads after the test rewrites the public `Inline { len }` enum field; the C++ inline length is a private member and the inline buffer is value-initialised, so there is no field to corrupt and no uninitialised byte to expose. |
| `large_inline_configuration_spills_lengths_not_representable_by_u8` | `tests/unit/packet_store_test.cpp:PacketStore.LargeInlineConfigurationSpillsLengthsNotRepresentableByU8`<br>`tests/unit/small_payload_test.cpp:SmallPayload.LargeInlineConfigurationSpillsLengthsNotRepresentableByU8` |
| `from_arc_reuses_large_payload_allocation` | `tests/unit/small_payload_test.cpp:SmallPayload.FromArcReusesLargePayloadAllocation` |
| `from_arc_keeps_small_payload_inline` | `tests/unit/small_payload_test.cpp:SmallPayload.FromArcKeepsSmallPayloadInline` |
| `queue_parking_keeps_owned_heap_when_arena_cannot_fit` | `tests/unit/packet_store_test.cpp:PacketStore.QueueParkingKeepsOwnedHeapWhenArenaCannotFit` |
| `canonical_small_payload_cost_preserves_inline_and_heap_boundaries` | `tests/unit/small_payload_test.cpp:SmallPayload.CanonicalSmallPayloadCostPreservesInlineAndHeapBoundaries` |

### `src/small_sort.rs`

| upstream test | C++ port |
| --- | --- |
| `comparator_sort_matches_standard_ordering` | `tests/unit/small_sort_test.cpp:SmallSort.ComparatorSortMatchesStandardOrdering` |
| `embedded_sort_matches_standard_for_routing_lists` | `tests/unit/small_sort_test.cpp:SmallSort.EmbeddedSortMatchesStandardForRoutingLists` |
| `string_heap_sort_large_ties_empty_unicode_and_capacities_match_values` | `tests/unit/small_sort_test.cpp:SmallSort.StringHeapSortLargeTiesEmptyUnicodeAndCapacitiesMatchValues` |
| `borrowed_string_heap_sort_matches_lexical_dedup_values` | `tests/unit/small_sort_test.cpp:SmallSort.BorrowedStringHeapSortMatchesLexicalDedupValues` |

### `src/tests/accepted_route_ownership.rs`

| upstream test | C++ port |
| --- | --- |
| `generic_retry_at_high_uptime_starts_its_own_deferral_clock` | `tests/router/tx_accepted_route_ownership_test.cpp:TxAcceptedRouteOwnership.GenericRetryAtHighUptimeStartsItsOwnDeferralClock` |
| `queue_metadata_growth_respects_target_alignment` | `tests/router/tx_accepted_route_ownership_test.cpp:TxAcceptedRouteOwnership.QueueMetadataGrowthRespectsTargetAlignment` |
| `additive_schema_priority_merge_keeps_accepted_ordered_band` | `tests/router/tx_accepted_route_ownership_test.cpp:TxAcceptedRouteOwnership.AdditiveSchemaPriorityMergeKeepsAcceptedOrderedBand` |

### `src/tests/accepted_tx_ownership.rs`

| upstream test | C++ port |
| --- | --- |
| `transmit_only_retry_stays_visible_during_callback` | `tests/router/tx_accepted_tx_ownership_test.cpp:TxAcceptedTxOwnership.TransmitOnlyRetryStaysVisibleDuringCallback` |
| `combined_worker_retry_stays_visible_during_callback` | `tests/router/tx_accepted_tx_ownership_test.cpp:TxAcceptedTxOwnership.CombinedWorkerRetryStaysVisibleDuringCallback` |
| `dispatch_unwind_releases_host_activity_counter` | `tests/router/tx_accepted_tx_ownership_test.cpp:TxAcceptedTxOwnership.DispatchUnwindReleasesHostActivityCounter` |
| `unrelated_typed_queue_does_not_block_and_packed_unknown_fails_closed` | `tests/router/tx_accepted_tx_ownership_test.cpp:TxAcceptedTxOwnership.UnrelatedTypedQueueDoesNotBlockAndPackedUnknownFailsClosed` |
| `advertised_owner_and_replay_remain_pending_until_actual_ack` | `tests/router/tx_accepted_tx_ownership_test.cpp:TxAcceptedTxOwnership.AdvertisedOwnerAndReplayRemainPendingUntilActualAck` |
| `codec_chunk_callback_and_busy_retry_keep_accepted_ownership` | `tests/router/tx_accepted_tx_ownership_test.cpp:TxAcceptedTxOwnership.CodecChunkCallbackAndBusyRetryKeepAcceptedOwnership` |

### `src/tests/ack_return_identity.rs`

| upstream test | C++ port |
| --- | --- |
| `completed_proxy_retry_replays_receipt_without_reopening_child_cohort` | `tests/router/reliable_ack_return_identity_test.cpp:ReliableAckReturnIdentity.CompletedProxyRetryReplaysReceiptWithoutReopeningChildCohort` |
| `zero_template_capacity_does_not_retain_timestamp_entries` | `tests/router/reliable_ack_return_identity_test.cpp:ReliableAckReturnIdentity.ZeroTemplateCapacityDoesNotRetainTimestampEntries` |
| `reliable_control_survives_a_missing_compact_dictionary` | `tests/router/reliable_ack_return_identity_test.cpp:ReliableAckReturnIdentity.ReliableControlSurvivesAMissingCompactDictionary` |
| `restarting_peer_discovery_request_refreshes_next_application_header` | `tests/router/reliable_ack_return_identity_test.cpp:ReliableAckReturnIdentity.RestartingPeerDiscoveryRequestRefreshesNextApplicationHeader` |
| `reliable_missing_route_is_an_error_and_same_packet_can_retry_after_discovery` | `tests/router/reliable_ack_return_identity_test.cpp:ReliableAckReturnIdentity.ReliableMissingRouteIsAnErrorAndSamePacketCanRetryAfterDiscovery` |
| `discovery_refresh_survives_a_missed_transport_template` | `tests/router/reliable_ack_return_identity_test.cpp:ReliableAckReturnIdentity.DiscoveryRefreshSurvivesAMissedTransportTemplate` |
| `compact_loss_must_not_change_packet_identity` | `tests/router/reliable_ack_return_identity_test.cpp:ReliableAckReturnIdentity.CompactLossMustNotChangePacketIdentity` |
| `generated_ack_keeps_original_sender_after_return_cache_eviction` | `tests/router/reliable_ack_return_identity_test.cpp:ReliableAckReturnIdentity.GeneratedAckKeepsOriginalSenderAfterReturnCacheEviction` |
| `compact_sender_ack_returns_after_cache_eviction` | `tests/router/reliable_ack_return_identity_test.cpp:ReliableAckReturnIdentity.CompactSenderAckReturnsAfterCacheEviction` |
| `wrapped_acks_use_reserved_headroom_during_memory_pressure` | `tests/router/reliable_ack_return_identity_test.cpp:ReliableAckReturnIdentity.WrappedAcksUseReservedHeadroomDuringMemoryPressure` |
| `legacy_ack_recovers_after_return_cache_churn_on_two_side_bridge` | `tests/router/reliable_ack_return_identity_test.cpp:ReliableAckReturnIdentity.LegacyAckRecoversAfterReturnCacheChurnOnTwoSideBridge` |
| `reliable_data_retry_survives_return_route_cache_churn` | `tests/router/reliable_ack_return_identity_test.cpp:ReliableAckReturnIdentity.ReliableDataRetrySurvivesReturnRouteCacheChurn` |
| `can_echo_cannot_redirect_a_queued_radio_receipt` | `tests/router/reliable_ack_return_identity_test.cpp:ReliableAckReturnIdentity.CanEchoCannotRedirectAQueuedRadioReceipt` |
| `queued_radio_receipt_survives_return_cache_eviction_and_echo` | `tests/router/reliable_ack_return_identity_test.cpp:ReliableAckReturnIdentity.QueuedRadioReceiptSurvivesReturnCacheEvictionAndEcho` |
| `final_command_retry_is_not_redelivered_after_telemetry_churn` | `tests/router/reliable_ack_return_identity_test.cpp:ReliableAckReturnIdentity.FinalCommandRetryIsNotRedeliveredAfterTelemetryChurn` |

### `src/tests/ack_split_horizon.rs`

| upstream test | C++ port |
| --- | --- |
| `named_receipts_do_not_escape_the_publishers_ingress_segment` | `tests/router/reliable_ack_split_horizon_test.cpp:ReliableAckSplitHorizon.NamedReceiptsDoNotEscapeThePublishersIngressSegment` |

### `src/tests/active_queued_types.rs`

| upstream test | C++ port |
| --- | --- |
| `active_types_same_different_last_holder_and_slot_reuse` | `tests/router/tx_active_queued_types_test.cpp:TxActiveQueuedTypes.ActiveTypesSameDifferentLastHolderAndSlotReuse` |
| `active_types_sixteen_known_then_exhaustion_is_conservative_until_release` | `tests/router/tx_active_queued_types_test.cpp:TxActiveQueuedTypes.ActiveTypesSixteenKnownThenExhaustionIsConservativeUntilRelease` |
| `active_types_unknown_and_per_slot_overflow_never_guess_absence` | `tests/router/tx_active_queued_types_test.cpp:TxActiveQueuedTypes.ActiveTypesUnknownAndPerSlotOverflowNeverGuessAbsence` |
| `active_types_concurrent_claims_and_unwind_release_without_state_lock_over_work` | `tests/router/tx_active_queued_types_test.cpp:TxActiveQueuedTypes.ActiveTypesConcurrentClaimsAndUnwindReleaseWithoutStateLockOverWork` |
| `active_types_actual_dispatch_error_releases_and_total_overflow_leaves_queue_owned` | `tests/router/tx_active_queued_types_test.cpp:TxActiveQueuedTypes.ActiveTypesActualDispatchErrorReleasesAndTotalOverflowLeavesQueueOwned` |
| `active_types_layout_reports_host_cost` | `tests/router/tx_active_queued_types_test.cpp:TxActiveQueuedTypes.ActiveTypesLayoutReportsHostCost` |
| `active_types_actual_callback_unwind_drops_guard_without_poisoning_state` | `tests/router/tx_active_queued_types_test.cpp:TxActiveQueuedTypes.ActiveTypesActualCallbackUnwindDropsGuardWithoutPoisoningState` |

### `src/tests/actual_bootstrap_arbitration.rs`

| upstream test | C++ port |
| --- | --- |
| `actual_two_catalog_router_under_capacity` | `tests/router/routing_bootstrap_arbitration_test.cpp:RoutingBootstrapArbitration.ActualTwoCatalogRouterUnderCapacity` |
| `actual_two_catalog_router_five_hz_pressure` | `tests/router/routing_bootstrap_arbitration_test.cpp:RoutingBootstrapArbitration.ActualTwoCatalogRouterFiveHzPressure` |
| `actual_host_queue_two_catalog_router_under_capacity` | `tests/router/routing_bootstrap_arbitration_test.cpp:RoutingBootstrapArbitration.ActualHostQueueTwoCatalogRouterUnderCapacity` |
| `required_multicatalog_service_one_hz` | `tests/router/routing_bootstrap_arbitration_test.cpp:RoutingBootstrapArbitration.RequiredMulticatalogServiceOneHz` |
| `required_multicatalog_service_five_hz_pressure` | `tests/router/routing_bootstrap_arbitration_test.cpp:RoutingBootstrapArbitration.RequiredMulticatalogServiceFiveHzPressure` |
| `required_multicatalog_service_idle_credit_then_synchronous_five_hz` | `tests/router/routing_bootstrap_arbitration_test.cpp:RoutingBootstrapArbitration.RequiredMulticatalogServiceIdleCreditThenSynchronousFiveHz` |
| `required_multicatalog_idle_bulk_finishes_exactly_without_assembly_expiry` | `tests/router/routing_bootstrap_arbitration_test.cpp:RoutingBootstrapArbitration.RequiredMulticatalogIdleBulkFinishesExactlyWithoutAssemblyExpiry` |

### `src/tests/anti_replay_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `every_copy_of_a_frame_is_delivered_once_however_late` | `tests/router/reliable_anti_replay_test.cpp:ReliableAntiReplay.EveryCopyOfAFrameIsDeliveredOnceHoweverLate` |
| `frames_below_the_window_are_dropped_unreceipted` | `tests/router/reliable_anti_replay_test.cpp:ReliableAntiReplay.FramesBelowTheWindowAreDroppedUnreceipted` |
| `a_restarted_source_is_delivered_and_its_old_copies_are_not` | `tests/router/reliable_anti_replay_test.cpp:ReliableAntiReplay.ARestartedSourceIsDeliveredAndItsOldCopiesAreNot` |
| `origin_sequence_wraps_without_loss_or_duplicates` | `tests/router/reliable_anti_replay_test.cpp:ReliableAntiReplay.OriginSequenceWrapsWithoutLossOrDuplicates` |
| `a_frame_whose_handling_failed_is_accepted_again` | `tests/router/reliable_anti_replay_test.cpp:ReliableAntiReplay.AFrameWhoseHandlingFailedIsAcceptedAgain` |

### `src/tests/batch_delta.rs`

| upstream test | C++ port |
| --- | --- |
| `round_trip_every_prefix_and_option` | `tests/unit/wire_bundle_test.cpp:BatchDelta.RoundTripEveryPrefixAndOption` |
| `same_stream_items_are_small` | `tests/unit/wire_bundle_test.cpp:BatchDelta.SameStreamItemsAreSmall` |
| `reliable_sequences_and_acks_survive` | `tests/unit/wire_bundle_test.cpp:BatchDelta.ReliableSequencesAndAcksSurvive` |
| `hop_sequences_of_one_type_stay_in_order_across_sources` | `tests/unit/wire_bundle_test.cpp:BatchDelta.HopSequencesOfOneTypeStayInOrderAcrossSources` |
| `budget_and_item_limit_refuse_without_change` | `tests/unit/wire_bundle_test.cpp:BatchDelta.BudgetAndItemLimitRefuseWithoutChange` |
| `rejects_side_frames_and_damage` | `tests/unit/wire_bundle_test.cpp:BatchDelta.RejectsSideFramesAndDamage` |
| `group_checks_deliver_intact_groups_of_a_damaged_batch` | `tests/unit/wire_bundle_test.cpp:BatchDelta.GroupChecksDeliverIntactGroupsOfADamagedBatch` |
| `fuzz_never_panics` | `tests/unit/wire_bundle_test.cpp:BatchDelta.FuzzNeverPanics` |
| `honest_capability_bits` | `tests/unit/wire_bundle_test.cpp:BatchDelta.HonestCapabilityBits` |
| `router_receives_every_frame_of_a_batch` | `tests/router/sidefx_batch_delta_test.cpp:SidefxBatchDelta.router_receives_every_frame_of_a_batch` |
| `router_ingress_refuses_group_check_batches` | `tests/router/sidefx_batch_delta_test.cpp:SidefxBatchDelta.router_ingress_refuses_group_check_batches` |
| `the_writer_bounds_the_payload_a_batch_rebuilds` | `tests/unit/wire_bundle_test.cpp:BatchDelta.TheWriterBoundsThePayloadABatchRebuilds` |
| `a_batch_rebuilding_too_much_payload_is_refused` | `tests/unit/wire_bundle_test.cpp:BatchDelta.ABatchRebuildingTooMuchPayloadIsRefused` |
| `a_writer_refusing_reliable_frames_refuses_them` | `tests/unit/wire_bundle_test.cpp:BatchDelta.AWriterRefusingReliableFramesRefusesThem` |

### `src/tests/batch_delta_report.rs`

| upstream test | C++ port |
| --- | --- |
| `batch_delta_report` (`#[ignore]`) | not ported: an `#[ignore]`d benchmark that only measures encode sizes / CPU time and prints (or writes) a report; it asserts nothing. |

### `src/tests/batch_router.rs`

| upstream test | C++ port |
| --- | --- |
| `data_waits_for_the_delay_then_arrives_in_one_batch` | `tests/router/sidefx_batch_router_test.cpp:SidefxBatchRouter.data_waits_for_the_delay_then_arrives_in_one_batch` |
| `commands_never_wait_behind_a_batch` | `tests/router/sidefx_batch_router_test.cpp:SidefxBatchRouter.commands_never_wait_behind_a_batch` |
| `full_batches_go_out_at_once_within_the_frame_budget` | `tests/router/sidefx_batch_router_test.cpp:SidefxBatchRouter.full_batches_go_out_at_once_within_the_frame_budget` |
| `reliable_types_never_wait` | `tests/router/sidefx_batch_router_test.cpp:SidefxBatchRouter.reliable_types_never_wait` |
| `ordered_streams_never_wait` | `tests/router/sidefx_batch_router_test.cpp:SidefxBatchRouter.ordered_streams_never_wait` |
| `duplicate_batches_are_suppressed_per_item` | `tests/router/sidefx_batch_router_test.cpp:SidefxBatchRouter.duplicate_batches_are_suppressed_per_item` |
| `a_refused_batch_stays_pending_until_the_side_takes_it` | `tests/router/sidefx_batch_router_test.cpp:SidefxBatchRouter.a_refused_batch_stays_pending_until_the_side_takes_it` |
| `a_relay_unpacks_and_batches_again_per_side` | `tests/router/sidefx_batch_router_test.cpp:SidefxBatchRouter.a_relay_unpacks_and_batches_again_per_side` |
| `fault_types_never_wait_even_without_a_scheduling_class` | `tests/router/sidefx_batch_router_test.cpp:SidefxBatchRouter.fault_types_never_wait_even_without_a_scheduling_class` |
| `a_due_batch_leaves_after_the_queued_commands` | `tests/router/sidefx_batch_router_test.cpp:SidefxBatchRouter.a_due_batch_leaves_after_the_queued_commands` |
| `a_frame_skipping_the_batch_sends_its_type_first` | `tests/router/sidefx_batch_router_test.cpp:SidefxBatchRouter.a_frame_skipping_the_batch_sends_its_type_first` |
| `a_batch_the_side_fails_for_good_is_dropped_and_counted` | `tests/router/sidefx_batch_router_test.cpp:SidefxBatchRouter.a_batch_the_side_fails_for_good_is_dropped_and_counted` |
| `router_batches_never_use_the_node_table` | `tests/router/sidefx_batch_router_test.cpp:SidefxBatchRouter.router_batches_never_use_the_node_table` |
| `the_next_batch_deadline_tells_a_loop_how_long_it_may_sleep` | `tests/router/sidefx_batch_router_test.cpp:SidefxBatchRouter.the_next_batch_deadline_tells_a_loop_how_long_it_may_sleep` |
| `removing_a_side_forgets_its_batch` | `tests/router/sidefx_batch_router_test.cpp:SidefxBatchRouter.removing_a_side_forgets_its_batch` |
| `peers_without_the_capability_get_single_frames` | `tests/router/sidefx_batch_router_test.cpp:SidefxBatchRouter.peers_without_the_capability_get_single_frames` |
| `a_batch_whose_peers_went_away_leaves_as_single_frames` | `tests/router/sidefx_batch_router_test.cpp:SidefxBatchRouter.a_batch_whose_peers_went_away_leaves_as_single_frames` |
| `control_and_urgent_types_are_exempt_by_type` | `tests/router/sidefx_batch_router_test.cpp:SidefxBatchRouter.control_and_urgent_types_are_exempt_by_type` |
| `the_waiting_type_bits_follow_the_batches` | `tests/router/sidefx_batch_router_test.cpp:SidefxBatchRouter.the_waiting_type_bits_follow_the_batches` |
| `command_types_are_exempt_by_type` | `tests/router/sidefx_batch_router_test.cpp:SidefxBatchRouter.command_types_are_exempt_by_type` |
| `a_stale_cached_answer_fails_toward_exempt` | `tests/router/sidefx_batch_router_test.cpp:SidefxBatchRouter.a_stale_cached_answer_fails_toward_exempt` |

### `src/tests/best_effort_dedupe_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `best_effort_frames_carry_an_origin` | `tests/router/rx_best_effort_dedupe_test.cpp:RxBestEffortDedupe.BestEffortFramesCarryAnOrigin` |
| `two_paths_at_high_rate_deliver_every_frame_exactly_once` | `tests/router/rx_best_effort_dedupe_test.cpp:RxBestEffortDedupe.TwoPathsAtHighRateDeliverEveryFrameExactlyOnce` |
| `a_relay_suppresses_duplicates_before_forwarding` | `tests/router/rx_best_effort_dedupe_test.cpp:RxBestEffortDedupe.ARelaySuppressesDuplicatesBeforeForwarding` |
| `repeated_copies_of_one_frame_are_dropped_however_late` | `tests/router/rx_best_effort_dedupe_test.cpp:RxBestEffortDedupe.RepeatedCopiesOfOneFrameAreDroppedHoweverLate` |
| `restarts_new_epoch_and_reused_epoch` | `tests/router/rx_best_effort_dedupe_test.cpp:RxBestEffortDedupe.RestartsNewEpochAndReusedEpoch` |
| `wraparound_and_echoes` | `tests/router/rx_best_effort_dedupe_test.cpp:RxBestEffortDedupe.WraparoundAndEchoes` |
| `sources_beyond_the_window_table_fall_back_to_packet_ids` | `tests/router/rx_best_effort_dedupe_test.cpp:RxBestEffortDedupe.SourcesBeyondTheWindowTableFallBackToPacketIds` |
| `bundles_carry_origins_as_deltas_and_rebuild_frames_exactly` | `tests/router/rx_best_effort_dedupe_test.cpp:RxBestEffortDedupe.BundlesCarryOriginsAsDeltasAndRebuildFramesExactly` |

### `src/tests/best_effort_endpoint_fanout.rs`

| upstream test | C++ port |
| --- | --- |
| `actual_gps_c_abi_reaches_can_roles_and_ground_station_once` | `tests/router/routing_best_effort_fanout_test.cpp:RoutingBestEffortFanout.ActualGpsCAbiReachesCanRolesAndGroundStationOnce` |
| `identical_endpoint_coverage_keeps_one_adaptive_path_per_publication` | `tests/router/routing_best_effort_fanout_test.cpp:RoutingBestEffortFanout.IdenticalEndpointCoverageKeepsOneAdaptivePathPerPublication` |
| `partial_overlap_reuses_selected_side_and_deduplicates_physical_egress` | `tests/router/routing_best_effort_fanout_test.cpp:RoutingBestEffortFanout.PartialOverlapReusesSelectedSideAndDeduplicatesPhysicalEgress` |
| `transient_backpressure_retries_only_unaccepted_role_with_original_identity` | `tests/router/routing_best_effort_fanout_test.cpp:RoutingBestEffortFanout.TransientBackpressureRetriesOnlyUnacceptedRoleWithOriginalIdentity` |
| `explicit_weighted_policy_and_reliable_best_overlap_remain_unchanged` | `tests/router/routing_best_effort_fanout_test.cpp:RoutingBestEffortFanout.ExplicitWeightedPolicyAndReliableBestOverlapRemainUnchanged` |
| `each_role_uses_its_shortest_path_without_reflected_radio_duplicates` | `tests/router/routing_best_effort_fanout_test.cpp:RoutingBestEffortFanout.EachRoleUsesItsShortestPathWithoutReflectedRadioDuplicates` |

### `src/tests/borrowed_election.rs`

| upstream test | C++ port |
| --- | --- |
| `borrowed_election_matches_owned_reference_for_partial_and_mixed_graphs` | `tests/router/routing_borrowed_election_test.cpp:RoutingBorrowedElection.BorrowedElectionMatchesOwnedReferenceForPartialAndMixedGraphs`<br>`tests/unit/discovery_test.cpp:DiscoveryElection.BorrowedElectionMatchesOwnedReferenceForPartialAndMixedGraphs` |

### `src/tests/bounded_fair_queue_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `small_canonical_reports_survive_fast_senders_fixed_ring_bursts` | `tests/router/rx_bounded_fair_queue_test.cpp:RxBoundedFairQueue.SmallCanonicalReportsSurviveFastSendersFixedRingBursts` |
| `slow_stream_survives_same_board_fast_stream_bursts` | `tests/router/rx_bounded_fair_queue_test.cpp:RxBoundedFairQueue.SlowStreamSurvivesSameBoardFastStreamBursts` |
| `fast_producer_preserves_slow_reports_at_each_queue_boundary` | `tests/router/rx_bounded_fair_queue_test.cpp:RxBoundedFairQueue.FastProducerPreservesSlowReportsAtEachQueueBoundary` |

### `src/tests/bounded_rx_priority_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `retained_slow_report_cannot_starve_behind_continuous_fast_data` | `tests/router/rx_bounded_rx_priority_test.cpp:RxBoundedRxPriority.RetainedSlowReportCannotStarveBehindContinuousFastData` |

### `src/tests/c_api_cache_invalidation.rs`

| upstream test | C++ port |
| --- | --- |
| `c_cache_retirement_validates_handles_and_optional_outputs` | `tests/capi/router_managed_test.cpp:CApiRouterManaged.CacheRetirementValidatesHandlesAndOptionalOutputs` |
| `c_callback_can_retire_rejected_packet_and_keep_exact_wire_retry` | `tests/capi/router_managed_test.cpp:CApiRouterManaged.CallbackCanRetireRejectedPacketAndKeepExactWireRetry` |

### `src/tests/c_api_sender_identity_match.rs`

| upstream test | C++ port |
| --- | --- |
| `c_sender_match_validates_counted_utf8_and_fails_closed` | `tests/capi/router_lifecycle_test.cpp:CApiRouter.SenderMatchValidatesCountedUtf8AndFailsClosed` |

### `src/tests/c_api_timesync_epoch.rs`

| upstream test | C++ port |
| --- | --- |
| `c_station_step_reports_epoch_status_and_translated_stamp_age` | `tests/router/timesync_c_api_epoch_test.cpp:TimesyncCApiEpoch.c_station_step_reports_epoch_status_and_translated_stamp_age` |

### `src/tests/chunk_assembly_memory_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `full_chunk_budget_reclaims_other_partial_transfers_before_active_schema` | `tests/unit/side_transport_test.cpp:SideTransportChunkAssemblyMemory.FullChunkBudgetReclaimsOtherPartialTransfersBeforeActiveSchema` |
| `duplicate_chunk_keeps_partial_transfers_but_oversize_transfer_is_rejected` | `tests/unit/side_transport_test.cpp:SideTransportChunkAssemblyMemory.DuplicateChunkKeepsPartialTransfersButOversizeTransferIsRejected` |
| `schema_sized_reassembly_allocates_exactly_and_preserves_order` | `tests/unit/side_transport_test.cpp:SideTransportChunkAssemblyMemory.SchemaSizedReassemblyAllocatesExactlyAndPreservesOrder` |
| `incomplete_or_noncontiguous_chunks_are_rejected` | `tests/unit/side_transport_test.cpp:SideTransportChunkAssemblyMemory.IncompleteOrNoncontiguousChunksAreRejected` |

### `src/tests/cold_control_codegen_equivalence.rs`

| upstream test | C++ port |
| --- | --- |
| `byte_fold_matches_original_empty_mixed_keys_and_phases` | `tests/router/reliable_cold_control_codegen_equivalence_test.cpp:ReliableColdControlCodegenEquivalence.ByteFoldMatchesOriginalEmptyMixedKeysAndPhases` |
| `saturation_operation_order_extremes_match_original_fold` | `tests/router/reliable_cold_control_codegen_equivalence_test.cpp:ReliableColdControlCodegenEquivalence.SaturationOperationOrderExtremesMatchOriginalFold` |
| `actual_receipt_scan_matches_ordered_cursor_max_and_exact_phase_owner` | `tests/router/reliable_cold_control_codegen_equivalence_test.cpp:ReliableColdControlCodegenEquivalence.ActualReceiptScanMatchesOrderedCursorMaxAndExactPhaseOwner` |

### `src/tests/compact_bundle.rs`

| upstream test | C++ port |
| --- | --- |
| `round_trip_rebuilds_every_canonical_frame_byte_for_byte` | `tests/unit/wire_bundle_test.cpp:CompactBundle.RoundTripRebuildsEveryCanonicalFrameByteForByte` |
| `bundling_shrinks_a_telemetry_train` | `tests/unit/wire_bundle_test.cpp:CompactBundle.BundlingShrinksATelemetryTrain` |
| `side_wrapped_sealed_and_damaged_frames_stay_standalone` | `tests/unit/wire_bundle_test.cpp:CompactBundle.SideWrappedSealedAndDamagedFramesStayStandalone` |
| `every_single_byte_corruption_is_rejected_whole` | `tests/unit/wire_bundle_test.cpp:CompactBundle.EverySingleByteCorruptionIsRejectedWhole` |
| `fuzz_decoder_behind_a_valid_crc` | `tests/unit/wire_bundle_test.cpp:CompactBundle.FuzzDecoderBehindAValidCrc` |
| `node_table_indices_round_trip_and_shrink_acks` | `tests/unit/wire_bundle_test.cpp:CompactBundle.NodeTableIndicesRoundTripAndShrinkAcks` |
| `a_different_node_table_drops_the_bundle` | `tests/unit/wire_bundle_test.cpp:CompactBundle.ADifferentNodeTableDropsTheBundle` |
| `a_bundle_side_hands_its_writer_canonical_frames` | `tests/router/sidefx_compact_bundle_test.cpp:SidefxCompactBundle.ABundleSideHandsItsWriterCanonicalFrames` |
| `routers_deliver_every_packet_through_bundles` | `tests/router/sidefx_compact_bundle_test.cpp:SidefxCompactBundle.RoutersDeliverEveryPacketThroughBundles` |
| `a_canonical_abort_decodes_with_no_prior_state` | `tests/router/sidefx_compact_bundle_test.cpp:SidefxCompactBundle.ACanonicalAbortDecodesWithNoPriorState` |

### `src/tests/compact_summary_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `ordered_pending_window_is_bounded_and_exhaustion_cancels_the_tail` | `tests/router/reliable_compact_summary_test.cpp:ReliableCompactSummary.OrderedPendingWindowIsBoundedAndExhaustionCancelsTheTail` |
| `unordered_end_to_end_exhaustion_is_counted_and_kept` | `tests/router/reliable_compact_summary_test.cpp:ReliableCompactSummary.UnorderedEndToEndExhaustionIsCountedAndKept` |
| `late_reliable_duplicates_are_not_delivered_twice_but_are_acked` | `tests/router/reliable_compact_summary_test.cpp:ReliableCompactSummary.LateReliableDuplicatesAreNotDeliveredTwiceButAreAcked` |
| `completing_older_sends_supersedes_them_for_ordered_and_unordered_types` | `tests/router/reliable_compact_summary_test.cpp:ReliableCompactSummary.CompletingOlderSendsSupersedesThemForOrderedAndUnorderedTypes` |
| `compact_reachability_survives_incomplete_detailed_topology` | `tests/router/reliable_compact_summary_test.cpp:ReliableCompactSummary.CompactReachabilitySurvivesIncompleteDetailedTopology` |

### `src/tests/compression_memory_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `compressible_payload_sets_compressed_flag_and_roundtrips` | `tests/unit/wire_format_test.cpp:CompressionMemory.CompressiblePayloadSetsCompressedFlagAndRoundtrips` |
| `below_threshold_payload_stays_uncompressed_and_roundtrips` | `tests/unit/wire_format_test.cpp:CompressionMemory.BelowThresholdPayloadStaysUncompressedAndRoundtrips` |
| `mixed_payload_workload_roundtrips_without_failures` | `tests/unit/wire_format_test.cpp:CompressionMemory.MixedPayloadWorkloadRoundtripsWithoutFailures` |

### `src/tests/concurrency_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `router_is_send_and_sync` | `tests/router/rx_concurrency_test.cpp:RxConcurrency.RouterIsSendAndSync` |
| `concurrent_rx_queue_is_thread_safe` | `tests/router/rx_concurrency_test.cpp:RxConcurrency.ConcurrentRxQueueIsThreadSafe` |
| `rtos_like_ingress_and_processing_no_deadlock` | `tests/router/rx_concurrency_test.cpp:RxConcurrency.RtosLikeIngressAndProcessingNoDeadlock` |
| `rtos_like_side_ingress_and_processing_no_deadlock` | `tests/router/rx_concurrency_test.cpp:RxConcurrency.RtosLikeSideIngressAndProcessingNoDeadlock` |
| `handler_can_reenter_router_without_deadlock` | `tests/router/rx_concurrency_test.cpp:RxConcurrency.HandlerCanReenterRouterWithoutDeadlock` |
| `concurrent_receive_packed_is_thread_safe` | `tests/router/rx_concurrency_test.cpp:RxConcurrency.ConcurrentReceivePackedIsThreadSafe` |
| `concurrent_logging_and_processing_is_thread_safe` | `tests/router/rx_concurrency_test.cpp:RxConcurrency.ConcurrentLoggingAndProcessingIsThreadSafe` |
| `concurrent_log_receive_and_process_mix_is_thread_safe` | `tests/router/rx_concurrency_test.cpp:RxConcurrency.ConcurrentLogReceiveAndProcessMixIsThreadSafe` |

### `src/tests/crc_once.rs`

| upstream test | C++ port |
| --- | --- |
| `queued_relay_frames_are_crc_checked_once_across_polls` | `tests/router/rx_crc_once_test.cpp:RxCrcOnce.QueuedRelayFramesAreCrcCheckedOnceAcrossPolls` |
| `retained_reliable_frames_are_not_rehashed_while_awaiting_receipts` | `tests/router/rx_crc_once_test.cpp:RxCrcOnce.RetainedReliableFramesAreNotRehashedWhileAwaitingReceipts` |
| `delivered_and_forwarded_frame_is_crc_checked_exactly_once` | `tests/router/rx_crc_once_test.cpp:RxCrcOnce.DeliveredAndForwardedFrameIsCrcCheckedExactlyOnce` |
| `corrupted_frames_are_rejected_at_every_ingress` | `tests/router/rx_crc_once_test.cpp:RxCrcOnce.CorruptedFramesAreRejectedAtEveryIngress` |

### `src/tests/data_conversion_types.rs`

| upstream test | C++ port |
| --- | --- |
| `data_as_f32_roundtrips_gps` | `tests/unit/packet_conversion_test.cpp:DataConversionTypes.DataAsF32RoundtripsGps` |
| `mismatched_typed_accessor_returns_type_mismatch` | `tests/unit/packet_conversion_test.cpp:DataConversionTypes.MismatchedTypedAccessorReturnsTypeMismatch` |
| `data_as_bool_decodes_nonzero` | `tests/unit/packet_conversion_test.cpp:DataConversionTypes.DataAsBoolDecodesNonzero` |

### `src/tests/dedupe_tests/header_templates.rs`

| upstream test | C++ port |
| --- | --- |
| `packed_side_header_templates_reduce_followup_frame_size` | `tests/router/sidefx_dedupe_header_templates_test.cpp:SidefxHeaderTemplates.PackedSideHeaderTemplatesReduceFollowupFrameSize` |
| `compact_templates_from_multiple_bus_producers_do_not_alias` | `tests/router/sidefx_dedupe_header_templates_test.cpp:SidefxHeaderTemplates.CompactTemplatesFromMultipleBusProducersDoNotAlias` |
| `compact_templates_are_disabled_after_shared_bus_discovery` | `tests/router/sidefx_dedupe_header_templates_test.cpp:SidefxHeaderTemplates.CompactTemplatesAreDisabledAfterSharedBusDiscovery` |
| `chunk_transfer_ids_do_not_collide_across_bus_producers` | `tests/router/sidefx_dedupe_header_templates_test.cpp:SidefxHeaderTemplates.ChunkTransferIdsDoNotCollideAcrossBusProducers` |
| `packed_side_header_templates_preserve_absolute_unchanged_timestamps` | `tests/router/sidefx_dedupe_header_templates_test.cpp:SidefxHeaderTemplates.PackedSideHeaderTemplatesPreserveAbsoluteUnchangedTimestamps` |
| `packed_side_timestamp_omission_policy_does_not_apply_to_other_types` | `tests/router/sidefx_dedupe_header_templates_test.cpp:SidefxHeaderTemplates.PackedSideTimestampOmissionPolicyDoesNotApplyToOtherTypes` |
| `packed_side_template_dictionary_is_bounded` | `tests/router/sidefx_dedupe_header_templates_test.cpp:SidefxHeaderTemplates.PackedSideTemplateDictionaryIsBounded` |
| `bounded_side_template_dictionaries_remain_synchronized` | `tests/router/sidefx_dedupe_header_templates_test.cpp:SidefxHeaderTemplates.BoundedSideTemplateDictionariesRemainSynchronized` |

### `src/tests/dedupe_tests/relay_dedupe.rs`

| upstream test | C++ port |
| --- | --- |
| `relay_deduplicates_identical_frames_per_side` | `tests/router/relay_dedupe_test.cpp:RelayDedupe.RelayDeduplicatesIdenticalFramesPerSide` |
| `relay_dedup_persists_across_time_advance` | `tests/router/relay_dedupe_test.cpp:RelayDedupe.RelayDedupPersistsAcrossTimeAdvance` |
| `relay_does_not_dedupe_different_frames_from_same_side` | `tests/router/relay_dedupe_test.cpp:RelayDedupe.RelayDoesNotDedupeDifferentFramesFromSameSide` |

### `src/tests/dedupe_tests/router_dedupe.rs`

| upstream test | C++ port |
| --- | --- |
| `router_rx_packed_deduplicates_identical_frames` | `tests/router/rx_dedupe_router_test.cpp:RxRouterDedupe.RouterRxPackedDeduplicatesIdenticalFrames` |
| `router_rx_packed_dedup_persists_across_time_advance` | `tests/router/rx_dedupe_router_test.cpp:RxRouterDedupe.RouterRxPackedDedupPersistsAcrossTimeAdvance` |
| `router_rx_packed_does_not_dedupe_different_frames` | `tests/router/rx_dedupe_router_test.cpp:RxRouterDedupe.RouterRxPackedDoesNotDedupeDifferentFrames` |
| `router_rx_packed_does_not_dedupe_same_payload_same_ms_when_nonce_differs` | `tests/router/rx_dedupe_router_test.cpp:RxRouterDedupe.RouterRxPackedDoesNotDedupeSamePayloadSameMsWhenNonceDiffers` |

### `src/tests/dedupe_tests/template_recovery.rs`

| upstream test | C++ port |
| --- | --- |
| `packed_sender_honors_smaller_discovered_peer_template_capacity` | `tests/router/sidefx_dedupe_template_recovery_test.cpp:SidefxTemplateRecovery.PackedSenderHonorsSmallerDiscoveredPeerTemplateCapacity` |
| `compact_side_recovers_when_initial_full_template_is_lost` | `tests/router/sidefx_dedupe_template_recovery_test.cpp:SidefxTemplateRecovery.CompactSideRecoversWhenInitialFullTemplateIsLost` |
| `topology_change_resynchronizes_a_missing_compact_template_immediately` | `tests/router/sidefx_dedupe_template_recovery_test.cpp:SidefxTemplateRecovery.TopologyChangeResynchronizesAMissingCompactTemplateImmediately` |
| `compact_header_target_misses_are_counted` | `tests/router/sidefx_dedupe_template_recovery_test.cpp:SidefxTemplateRecovery.CompactHeaderTargetMissesAreCounted` |
| `packed_side_chunking_reassembles_for_fixed_size_links` | `tests/router/p2p_relay_test.cpp:P2pRelay.PackedSideChunkingReassemblesForFixedSizeLinks` |

### `src/tests/discovery_bootstrap_causal.rs`

| upstream test | C++ port |
| --- | --- |
| `default_three_discovers_and_delivers_healthy` | `tests/router/routing_discovery_bootstrap_test.cpp:RoutingDiscoveryBootstrap.DefaultThreeDiscoversAndDeliversHealthy` |
| `point_to_point_application_and_schema_stay_sequenced` | `tests/router/routing_discovery_bootstrap_test.cpp:RoutingDiscoveryBootstrap.PointToPointApplicationAndSchemaStaySequenced` |
| `exact_four_bootstrap_types_only` | `tests/router/routing_discovery_bootstrap_test.cpp:RoutingDiscoveryBootstrap.ExactFourBootstrapTypesOnly` |
| `default_periodic_repairs_initial_third_bootstrap_loss` | `tests/router/routing_discovery_bootstrap_test.cpp:RoutingDiscoveryBootstrap.DefaultPeriodicRepairsInitialThirdBootstrapLoss` |

### `src/tests/discovery_liveness/routes_and_liveness.rs`

| upstream test | C++ port |
| --- | --- |
| `new_peer_and_schema_cannot_evict_existing_routes` | `tests/router/routing_discovery_liveness_routes_test.cpp:RoutingDiscoveryLivenessRoutes.NewPeerAndSchemaCannotEvictExistingRoutes` |
| `schema_reclaims_queued_data_before_refusing_update` | `tests/router/routing_discovery_liveness_routes_test.cpp:RoutingDiscoveryLivenessRoutes.SchemaReclaimsQueuedDataBeforeRefusingUpdate` |
| `keepalive_fits_reserved_control_headroom` | `tests/router/routing_discovery_liveness_routes_test.cpp:RoutingDiscoveryLivenessRoutes.KeepaliveFitsReservedControlHeadroom` |
| `discovery_snapshot_reclaims_telemetry_but_preserves_commands_and_acks` | `tests/router/routing_discovery_liveness_routes_test.cpp:RoutingDiscoveryLivenessRoutes.DiscoverySnapshotReclaimsTelemetryButPreservesCommandsAndAcks` |
| `stable_network_sends_liveness_without_periodic_route_or_schema_refresh` | `tests/router/routing_discovery_liveness_routes_test.cpp:RoutingDiscoveryLivenessRoutes.StableNetworkSendsLivenessWithoutPeriodicRouteOrSchemaRefresh` |
| `ordinary_native_and_packed_traffic_renew_only_the_matching_peer` | `tests/router/routing_discovery_liveness_routes_test.cpp:RoutingDiscoveryLivenessRoutes.OrdinaryNativeAndPackedTrafficRenewOnlyTheMatchingPeer` |
| `delayed_liveness_send_does_not_cause_an_immediate_refresh_burst` | `tests/router/routing_discovery_liveness_routes_test.cpp:RoutingDiscoveryLivenessRoutes.DelayedLivenessSendDoesNotCauseAnImmediateRefreshBurst` |
| `compact_frames_refresh_live_peer_at_ingress_without_dispatch` | `tests/router/routing_discovery_liveness_routes_test.cpp:RoutingDiscoveryLivenessRoutes.CompactFramesRefreshLivePeerAtIngressWithoutDispatch` |
| `stable_noop_poll_does_not_reserve_scratch_or_shed_data` | `tests/router/routing_discovery_liveness_routes_test.cpp:RoutingDiscoveryLivenessRoutes.StableNoopPollDoesNotReserveScratchOrShedData` |

### `src/tests/discovery_liveness/transfers_and_pressure.rs`

| upstream test | C++ port |
| --- | --- |
| `lost_chunk_cannot_poison_later_frames_from_same_router` | `tests/router/routing_discovery_liveness_transfers_test.cpp:RoutingDiscoveryLivenessTransfers.LostChunkCannotPoisonLaterFramesFromSameRouter` |
| `incomplete_side_transfers_stay_bounded_under_repeated_loss` | `tests/router/routing_discovery_liveness_transfers_test.cpp:RoutingDiscoveryLivenessTransfers.IncompleteSideTransfersStayBoundedUnderRepeatedLoss` |
| `unacknowledged_schema_does_not_silence_discovery_liveness` | `tests/router/routing_discovery_liveness_transfers_test.cpp:RoutingDiscoveryLivenessTransfers.UnacknowledgedSchemaDoesNotSilenceDiscoveryLiveness` |
| `queue_service_expires_incomplete_transfers_without_new_fragments` | `tests/router/routing_discovery_liveness_transfers_test.cpp:RoutingDiscoveryLivenessTransfers.QueueServiceExpiresIncompleteTransfersWithoutNewFragments` |
| `discovery_growth_drops_telemetry_before_live_routes` | `tests/router/routing_discovery_liveness_transfers_test.cpp:RoutingDiscoveryLivenessTransfers.DiscoveryGrowthDropsTelemetryBeforeLiveRoutes` |
| `known_discovery_survives_snapshot_memory_pressure` | `tests/router/routing_discovery_liveness_transfers_test.cpp:RoutingDiscoveryLivenessTransfers.KnownDiscoverySurvivesSnapshotMemoryPressure` |
| `compact_address_and_topology_bootstrap_fit_bounded_headroom` | `tests/router/routing_discovery_liveness_transfers_test.cpp:RoutingDiscoveryLivenessTransfers.CompactAddressAndTopologyBootstrapFitBoundedHeadroom` |
| `chunked_schema_resumes_after_transport_backpressure` | `tests/router/routing_discovery_liveness_transfers_test.cpp:RoutingDiscoveryLivenessTransfers.ChunkedSchemaResumesAfterTransportBackpressure` |

### `src/tests/error_display_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `every_error_formats_without_recursing` | `tests/unit/packet_conversion_test.cpp:ErrorDisplay.EveryErrorFormatsWithoutRecursing` |

### `src/tests/failover_min_selection.rs`

| upstream test | C++ port |
| --- | --- |
| `failover_min_matches_original_sort_exhaustive_and_preserves_allocation` | `tests/router/routing_failover_min_selection_test.cpp:RoutingFailoverMinSelection.FailoverMinMatchesOriginalSortExhaustiveAndPreservesAllocation` |
| `failover_min_public_policy_controls_keep_fanout_weighted_and_source_scopes` | `tests/router/routing_failover_min_selection_test.cpp:RoutingFailoverMinSelection.FailoverMinPublicPolicyControlsKeepFanoutWeightedAndSourceScopes` |

### `src/tests/fair_victim_differential.rs`

| upstream test | C++ port |
| --- | --- |
| `tagged_victim_selection_matches_on_the_spot_classification` | `tests/router/rx_fair_victim_differential_test.cpp:RxFairVictimDifferential.TaggedVictimSelectionMatchesOnTheSpotClassification` |

### `src/tests/fec_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `lost_frame_is_rebuilt_from_the_blocks_repair` | `tests/router/sidefx_fec_test.cpp:SidefxFec.LostFrameIsRebuiltFromTheBlocksRepair` |
| `unarmed_receiver_cannot_repair_the_first_block` | `tests/router/sidefx_fec_test.cpp:SidefxFec.UnarmedReceiverCannotRepairTheFirstBlock` |
| `discovery_capability_arms_the_receiver_before_the_first_block` | `tests/router/sidefx_fec_test.cpp:SidefxFec.DiscoveryCapabilityArmsTheReceiverBeforeTheFirstBlock` |
| `partial_block_flushes_on_deadline` | `tests/router/sidefx_fec_test.cpp:SidefxFec.PartialBlockFlushesOnDeadline` |
| `side_without_fec_sends_no_repairs` | `tests/router/sidefx_fec_test.cpp:SidefxFec.SideWithoutFecSendsNoRepairs` |
| `auto_side_without_a_known_peer_sends_nothing` | `tests/router/sidefx_fec_test.cpp:SidefxFec.AutoSideWithoutAKnownPeerSendsNothing` |
| `small_mtu_side_sends_split_repairs_and_recovers_a_chunk` | `tests/router/sidefx_fec_test.cpp:SidefxFec.SmallMtuSideSendsSplitRepairsAndRecoversAChunk` |
| `set_side_fec_validates_and_resets` | `tests/router/sidefx_fec_test.cpp:SidefxFec.SetSideFecValidatesAndResets` |
| `adaptive_side_follows_the_loss_hint` | `tests/router/sidefx_fec_test.cpp:SidefxFec.AdaptiveSideFollowsTheLossHint` |
| `receiver_loss_estimate_drives_the_reverse_direction` | `tests/router/sidefx_fec_test.cpp:SidefxFec.ReceiverLossEstimateDrivesTheReverseDirection` |
| `hop_reliable_retransmissions_are_not_protected` | `tests/router/sidefx_fec_test.cpp:SidefxFec.HopReliableRetransmissionsAreNotProtected` |
| `relay_repairs_on_ingress_and_reprotects_on_egress` | `tests/router/sidefx_fec_test.cpp:SidefxFec.RelayRepairsOnIngressAndReprotectsOnEgress` |
| `bundle_writer_protects_its_bundles` | `tests/router/sidefx_fec_test.cpp:SidefxFec.BundleWriterProtectsItsBundles` |
| `high_side_ids_use_fec` | `tests/router/sidefx_fec_test.cpp:SidefxFec.HighSideIdsUseFec` |
| `isr_queued_frames_get_fec_in_task_context` | `tests/router/sidefx_fec_test.cpp:SidefxFec.IsrQueuedFramesGetFecInTaskContext` |
| `isr_queue_drained_in_one_pass_still_recovers` | `tests/router/sidefx_fec_test.cpp:SidefxFec.IsrQueueDrainedInOnePassStillRecovers` |
| `auto_clean_link_sends_only_bounded_probes` | `tests/router/sidefx_fec_auto_test.cpp:SidefxFec.AutoCleanLinkSendsOnlyBoundedProbes` |
| `auto_lossy_link_turns_repairs_on` | `tests/router/sidefx_fec_auto_test.cpp:SidefxFec.AutoLossyLinkTurnsRepairsOn` |
| `explicit_off_and_router_switch_never_send_repairs` | `tests/router/sidefx_fec_auto_test.cpp:SidefxFec.ExplicitOffAndRouterSwitchNeverSendRepairs` |
| `shared_bus_auto_side_sends_nothing` | `tests/router/sidefx_fec_auto_test.cpp:SidefxFec.SharedBusAutoSideSendsNothing` |
| `auto_report` (`#[ignore]`) | `tests/router/sidefx_fec_auto_test.cpp:SidefxFec.DISABLED_AutoReport` |

### `src/tests/forget_peer.rs`

| upstream test | C++ port |
| --- | --- |
| `forgetting_a_peer_retires_it_from_pending_frames` | `tests/router/routing_forget_peer_test.cpp:RoutingForgetPeer.ForgettingAPeerRetiresItFromPendingFrames` |
| `forgetting_a_peer_never_completes_an_abort_or_urgent_frame` | `tests/router/routing_forget_peer_test.cpp:RoutingForgetPeer.ForgettingAPeerNeverCompletesAnAbortOrUrgentFrame` |
| `an_owner_that_missed_every_retry_is_retired_not_the_stream` | `tests/router/routing_forget_peer_test.cpp:RoutingForgetPeer.AnOwnerThatMissedEveryRetryIsRetiredNotTheStream` |
| `after_forgetting_the_primary_a_frame_still_reaches_a_board_behind_the_relay` | `tests/router/routing_forget_peer_test.cpp:RoutingForgetPeer.AfterForgettingThePrimaryAFrameStillReachesABoardBehindTheRelay` |
| `a_board_behind_the_relay_keeps_resolving_a_peer_another_station_forgot` | `tests/router/routing_forget_peer_test.cpp:RoutingForgetPeer.ABoardBehindTheRelayKeepsResolvingAPeerAnotherStationForgot` |

### `src/tests/handler_failure_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `local_handler_failure_sends_error_packet_to_other_locals` | `tests/router/tx_handler_failure_test.cpp:TxHandlerFailure.LocalHandlerFailureSendsErrorPacketToOtherLocals` |
| `tx_failure_sends_error_packet_to_all_local_endpoints` | `tests/router/tx_handler_failure_test.cpp:TxHandlerFailure.TxFailureSendsErrorPacketToAllLocalEndpoints` |
| `remote_only_tx_failure_is_bounded_and_not_reported_over_failed_side` | `tests/router/tx_handler_failure_test.cpp:TxHandlerFailure.RemoteOnlyTxFailureIsBoundedAndNotReportedOverFailedSide` |

### `src/tests/hop_first_offer_ownership.rs`

| upstream test | C++ port |
| --- | --- |
| `actual_hop_owner_layout` | not ported: only prints Rust's size_of/align_of of ReliableSent (no assertion; the Rust size lives in rust_size::RELIABLE_SENT). |
| `first_refusal_retries_same_original_sequence_without_wire_acceptance_claim` | `tests/router/reliable_hop_first_offer_ownership_test.cpp:ReliableHopFirstOfferOwnership.FirstRefusalRetriesSameOriginalSequenceWithoutWireAcceptanceClaim` |
| `forced_filter_collision_different_payload_never_coalesces` | `tests/router/reliable_hop_first_offer_ownership_test.cpp:ReliableHopFirstOfferOwnership.ForcedFilterCollisionDifferentPayloadNeverCoalesces` |
| `same_pid_different_frozen_recipients_never_coalesces` | `tests/router/reliable_hop_first_offer_ownership_test.cpp:ReliableHopFirstOfferOwnership.SamePidDifferentFrozenRecipientsNeverCoalesces` |
| `busy_and_refused_replay_admission_do_not_spend_retry_budget_or_timestamp_key` | `tests/router/reliable_hop_first_offer_ownership_test.cpp:ReliableHopFirstOfferOwnership.BusyAndRefusedReplayAdmissionDoNotSpendRetryBudgetOrTimestampKey` |
| `memory_refusal_has_no_callback_or_sequence_commit` | `tests/router/reliable_hop_first_offer_ownership_test.cpp:ReliableHopFirstOfferOwnership.MemoryRefusalHasNoCallbackOrSequenceCommit` |
| `side_retirement_cannot_resurrect_retained_pending_owner` | `tests/router/reliable_hop_first_offer_ownership_test.cpp:ReliableHopFirstOfferOwnership.SideRetirementCannotResurrectRetainedPendingOwner` |
| `concurrent_and_reentrant_producers_cannot_rollback_or_consume_sequences` | `tests/router/reliable_hop_first_offer_ownership_test.cpp:ReliableHopFirstOfferOwnership.ConcurrentAndReentrantProducersCannotRollbackOrConsumeSequences` |
| `public_inline_ack_before_callback_return_retires_exact_committed_owner` | `tests/router/reliable_hop_first_offer_ownership_test.cpp:ReliableHopFirstOfferOwnership.PublicInlineAckBeforeCallbackReturnRetiresExactCommittedOwner` |
| `fragmented_partial_offer_resumes_same_canonical_owner_without_repeating_prefix` | `tests/router/reliable_hop_first_offer_ownership_test.cpp:ReliableHopFirstOfferOwnership.FragmentedPartialOfferResumesSameCanonicalOwnerWithoutRepeatingPrefix` |
| `replay_queue_refusal_retains_original_pending_owner_without_spending_attempt` | `tests/router/reliable_hop_first_offer_ownership_test.cpp:ReliableHopFirstOfferOwnership.ReplayQueueRefusalRetainsOriginalPendingOwnerWithoutSpendingAttempt` |
| `permanent_failure_after_commit_fails_ordered_stream_without_reusing_sequence` | `tests/router/reliable_hop_first_offer_ownership_test.cpp:ReliableHopFirstOfferOwnership.PermanentFailureAfterCommitFailsOrderedStreamWithoutReusingSequence` |
| `actual_managed_pending_owner_and_exact_comparison_survive_compaction_without_pins` | `tests/router/reliable_hop_first_offer_ownership_test.cpp:ReliableHopFirstOfferOwnership.ActualManagedPendingOwnerAndExactComparisonSurviveCompactionWithoutPins` |
| `ack_before_any_active_offer_cannot_retire_pending_owner` | `tests/router/reliable_hop_first_offer_ownership_test.cpp:ReliableHopFirstOfferOwnership.AckBeforeAnyActiveOfferCannotRetirePendingOwner` |
| `active_ack_followed_by_callback_busy_cannot_retire_pending_owner` | `tests/router/reliable_hop_first_offer_ownership_test.cpp:ReliableHopFirstOfferOwnership.ActiveAckFollowedByCallbackBusyCannotRetirePendingOwner` |
| `exact_bound_receipt_during_active_offer_retires_after_success_at_same_clock` | `tests/router/reliable_hop_first_offer_ownership_test.cpp:ReliableHopFirstOfferOwnership.ExactBoundReceiptDuringActiveOfferRetiresAfterSuccessAtSameClock` |
| `ack_removing_completed_row_during_replay_callback_never_resurrects_it` | `tests/router/reliable_hop_first_offer_ownership_test.cpp:ReliableHopFirstOfferOwnership.AckRemovingCompletedRowDuringReplayCallbackNeverResurrectsIt` |

### `src/tests/hop_outage_resync.rs`

| upstream test | C++ port |
| --- | --- |
| `schema_stream_resumes_after_replies_were_lost_longer_than_its_retries` | `tests/router/reliable_hop_outage_resync_test.cpp:ReliableHopOutageResync.SchemaStreamResumesAfterRepliesWereLostLongerThanItsRetries` |
| `schema_stream_resumes_after_replies_were_held_longer_than_its_retries` | `tests/router/reliable_hop_outage_resync_test.cpp:ReliableHopOutageResync.SchemaStreamResumesAfterRepliesWereHeldLongerThanItsRetries` |
| `application_hop_stream_resumes_after_an_outage_longer_than_its_retries` | `tests/router/reliable_hop_outage_resync_test.cpp:ReliableHopOutageResync.ApplicationHopStreamResumesAfterAnOutageLongerThanItsRetries` |
| `application_hop_stream_resumes_when_only_the_acks_were_lost` | `tests/router/reliable_hop_outage_resync_test.cpp:ReliableHopOutageResync.ApplicationHopStreamResumesWhenOnlyTheAcksWereLost` |
| `application_hop_stream_resumes_when_the_acks_arrive_late` | `tests/router/reliable_hop_outage_resync_test.cpp:ReliableHopOutageResync.ApplicationHopStreamResumesWhenTheAcksArriveLate` |

### `src/tests/independent_side_tx_relay.rs`

| upstream test | C++ port |
| --- | --- |
| `blocked_transport_does_not_block_an_independent_side_but_serializes_itself` | `tests/router/relay_independent_side_tx_test.cpp:RelayIndependentSideTx.BlockedTransportDoesNotBlockAnIndependentSideButSerializesItself` |

### `src/tests/independent_side_tx_router.rs`

| upstream test | C++ port |
| --- | --- |
| `blocked_transport_does_not_block_an_independent_side_but_serializes_itself` | `tests/router/tx_independent_side_tx_router_test.cpp:TxIndependentSideTxRouter.BlockedTransportDoesNotBlockAnIndependentSideButSerializesItself` |

### `src/tests/ingress_target_filter.rs`

| upstream test | C++ port |
| --- | --- |
| `overheard_frozen_holder_keeps_liveness_without_copy_or_rx_queue_slot` | `tests/router/routing_ingress_target_filter_test.cpp:RoutingIngressTargetFilter.OverheardFrozenHolderKeepsLivenessWithoutCopyOrRxQueueSlot`<br>`tests/router/rx_ingress_target_filter_test.cpp:RxIngressTargetFilter.OverheardFrozenHolderKeepsLivenessWithoutCopyOrRxQueueSlot` |
| `unknown_mixed_local_or_alternate_holders_keep_normal_receive` | `tests/router/routing_ingress_target_filter_test.cpp:RoutingIngressTargetFilter.UnknownMixedLocalOrAlternateHoldersKeepNormalReceive`<br>`tests/router/rx_ingress_target_filter_test.cpp:RxIngressTargetFilter.UnknownMixedLocalOrAlternateHoldersKeepNormalReceive` |
| `stale_routes_managed_values_and_explicit_policy_keep_normal_receive` | `tests/router/routing_ingress_target_filter_test.cpp:RoutingIngressTargetFilter.StaleRoutesManagedValuesAndExplicitPolicyKeepNormalReceive`<br>`tests/router/rx_ingress_target_filter_test.cpp:RxIngressTargetFilter.StaleRoutesManagedValuesAndExplicitPolicyKeepNormalReceive` |
| `hop_reliability_and_corrupt_frames_are_not_silently_consumed` | `tests/router/routing_ingress_target_filter_test.cpp:RoutingIngressTargetFilter.HopReliabilityAndCorruptFramesAreNotSilentlyConsumed`<br>`tests/router/rx_ingress_target_filter_test.cpp:RxIngressTargetFilter.HopReliabilityAndCorruptFramesAreNotSilentlyConsumed` |
| `runtime_added_schema_and_unsequenced_reliable_data_remain_dynamic` | `tests/router/routing_ingress_target_filter_test.cpp:RoutingIngressTargetFilter.RuntimeAddedSchemaAndUnsequencedReliableDataRemainDynamic`<br>`tests/router/rx_ingress_target_filter_test.cpp:RxIngressTargetFilter.RuntimeAddedSchemaAndUnsequencedReliableDataRemainDynamic` |
| `known_discovery_checks_crc_once_and_preserves_liveness_and_rejection` | `tests/router/routing_ingress_target_filter_test.cpp:RoutingIngressTargetFilter.KnownDiscoveryChecksCrcOnceAndPreservesLivenessAndRejection`<br>`tests/router/rx_ingress_target_filter_test.cpp:RxIngressTargetFilter.KnownDiscoveryChecksCrcOnceAndPreservesLivenessAndRejection` |

### `src/tests/managed_order_side_gate_causal/direct_dispatch.rs`

| upstream test | C++ port |
| --- | --- |
| `compressed_direct_local_stages_plaintext_outside_core` | `tests/router/tx_managed_order_direct_dispatch_test.cpp:TxManagedOrderDirectDispatch.CompressedDirectLocalStagesPlaintextOutsideCore` |
| `inactive_trace_never_constructs_metadata_value` | `tests/router/tx_managed_order_direct_dispatch_test.cpp:TxManagedOrderDirectDispatch.InactiveTraceNeverConstructsMetadataValue` |
| `direct_two_selected_sides_are_attempted_before_return` | `tests/router/tx_managed_order_direct_dispatch_test.cpp:TxManagedOrderDirectDispatch.DirectTwoSelectedSidesAreAttemptedBeforeReturn` |
| `direct_busy_first_still_attempts_second_before_return` | `tests/router/tx_managed_order_direct_dispatch_test.cpp:TxManagedOrderDirectDispatch.DirectBusyFirstStillAttemptsSecondBeforeReturn` |
| `sibling_token_exhaustion_preserves_original_before_conversion` | `tests/router/tx_managed_order_direct_dispatch_test.cpp:TxManagedOrderDirectDispatch.SiblingTokenExhaustionPreservesOriginalBeforeConversion` |
| `ordinary_group_schema_contention_preserves_synchronous_admission` | `tests/router/tx_managed_order_direct_dispatch_test.cpp:TxManagedOrderDirectDispatch.OrdinaryGroupSchemaContentionPreservesSynchronousAdmission` |
| `actual_side_capacity_pressure_retains_original_until_available` | `tests/router/tx_managed_order_direct_dispatch_test.cpp:TxManagedOrderDirectDispatch.ActualSideCapacityPressureRetainsOriginalUntilAvailable` |

### `src/tests/managed_order_side_gate_causal/local_expiry.rs`

| upstream test | C++ port |
| --- | --- |
| `constrained_ring_group_refusal_has_no_output_or_hidden_reservation` | `tests/router/tx_managed_order_local_expiry_test.cpp:TxManagedOrderLocalExpiry.ConstrainedRingGroupRefusalHasNoOutputOrHiddenReservation` |
| `retired_local_expiry_cannot_cancel_fresh_same_type_owner` | `tests/router/tx_managed_order_local_expiry_test.cpp:TxManagedOrderLocalExpiry.RetiredLocalExpiryCannotCancelFreshSameTypeOwner` |
| `retired_known_local_work_never_falls_back_to_ordinary_send` | `tests/router/tx_managed_order_local_expiry_test.cpp:TxManagedOrderLocalExpiry.RetiredKnownLocalWorkNeverFallsBackToOrdinarySend` |

### `src/tests/managed_order_side_gate_causal/original_order.rs`

| upstream test | C++ port |
| --- | --- |
| `healthy_original_order_control` | `tests/router/tx_managed_order_original_order_test.cpp:TxManagedOrderOriginalOrder.HealthyOriginalOrderControl` |
| `direct_after_tail_discovery_collision_original_order` | `tests/router/tx_managed_order_original_order_test.cpp:TxManagedOrderOriginalOrder.DirectAfterTailDiscoveryCollisionOriginalOrder` |
| `discovery_active_before_admission_preserves_original_owner_control` | `tests/router/tx_managed_order_original_order_test.cpp:TxManagedOrderOriginalOrder.DiscoveryActiveBeforeAdmissionPreservesOriginalOwnerControl` |
| `shared_default_sender_observation_control` | `tests/router/tx_managed_order_original_order_test.cpp:TxManagedOrderOriginalOrder.SharedDefaultSenderObservationControl` |
| `three_distinct_default_shared_side_unsequenced_collision` | `tests/router/tx_managed_order_original_order_test.cpp:TxManagedOrderOriginalOrder.ThreeDistinctDefaultSharedSideUnsequencedCollision` |
| `three_distinct_rfd_shared_side_unsequenced_collision` | `tests/router/tx_managed_order_original_order_test.cpp:TxManagedOrderOriginalOrder.ThreeDistinctRfdSharedSideUnsequencedCollision` |
| `shared_known_anchor_zero_and_token_remain_exact` | `tests/router/tx_managed_order_original_order_test.cpp:TxManagedOrderOriginalOrder.SharedKnownAnchorZeroAndTokenRemainExact` |
| `concurrently_claimed_late_refusal_keeps_first_anchor` | `tests/router/tx_managed_order_original_order_test.cpp:TxManagedOrderOriginalOrder.ConcurrentlyClaimedLateRefusalKeepsFirstAnchor` |
| `slow_first_success_does_not_start_group_ttl` | `tests/router/tx_managed_order_original_order_test.cpp:TxManagedOrderOriginalOrder.SlowFirstSuccessDoesNotStartGroupTtl` |
| `packed_local_origin_is_numeric_crc_checked_and_foreign_inert` | `tests/router/tx_managed_order_original_order_test.cpp:TxManagedOrderOriginalOrder.PackedLocalOriginIsNumericCrcCheckedAndForeignInert` |
| `queued_two_sides_one_busy_success_never_replays` | `tests/router/tx_managed_order_original_order_test.cpp:TxManagedOrderOriginalOrder.QueuedTwoSidesOneBusySuccessNeverReplays` |

### `src/tests/mod.rs`

| upstream test | C++ port |
| --- | --- |
| `recent_rx_cache_preallocates_and_reserves_shared_budget` | `tests/router/routing_tests_mod_test.cpp:RoutingTestsMod.RecentRxCachePreallocatesAndReservesSharedBudget` |
| `router_sender_id_can_be_updated_at_runtime_for_emitted_packets` | `tests/router/routing_tests_mod_test.cpp:RoutingTestsMod.RouterSenderIdCanBeUpdatedAtRuntimeForEmittedPackets` |
| `runtime_sender_id_updates_are_reflected_in_topology_exports` | `tests/router/routing_tests_mod_test.cpp:RoutingTestsMod.RuntimeSenderIdUpdatesAreReflectedInTopologyExports` |
| `helpers_packet_hex_to_string` | `tests/unit/packet_test.cpp:PacketMod.HelpersPacketHexToString` |
| `router_and_relay_side_churn_reclaims_names_and_reuses_slots` | `tests/router/routing_tests_mod_test.cpp:RoutingTestsMod.RouterAndRelaySideChurnReclaimsNamesAndReusesSlots` |
| `helpers_copy_telemetry_packet` | `tests/unit/packet_test.cpp:PacketMod.HelpersCopyTelemetryPacket` |
| `scheduler_reserves_discovery_and_shared_state_priority_bands` | `tests/unit/message_meta_test.cpp:MessageMeta.SchedulerReservesDiscoveryAndSharedStatePriorityBands`<br>`tests/unit/packet_test.cpp:PacketMod.SchedulerReservesDiscoveryAndSharedStatePriorityBands` |

### `src/tests/multipath_scheduling.rs`

| upstream test | C++ port |
| --- | --- |
| `four_frame_burst_spills_only_the_frame_that_arrives_as_soon_over_the_slow_path` | `tests/router/routing_multipath_scheduling_test.cpp:RoutingMultipathScheduling.FourFrameBurstSpillsOnlyTheFrameThatArrivesAsSoonOverTheSlowPath` |
| `light_traffic_stays_on_the_low_latency_path` | `tests/router/routing_multipath_scheduling_test.cpp:RoutingMultipathScheduling.LightTrafficStaysOnTheLowLatencyPath` |
| `sustained_load_uses_both_paths_in_proportion_to_expected_delivery` | `tests/router/routing_multipath_scheduling_test.cpp:RoutingMultipathScheduling.SustainedLoadUsesBothPathsInProportionToExpectedDelivery` |
| `urgent_frames_go_on_every_live_path_fastest_first` | `tests/router/routing_multipath_scheduling_test.cpp:RoutingMultipathScheduling.UrgentFramesGoOnEveryLivePathFastestFirst` |
| `a_quiet_link_gets_backup_copies_then_only_probes_then_recovers` | `tests/router/routing_multipath_scheduling_test.cpp:RoutingMultipathScheduling.AQuietLinkGetsBackupCopiesThenOnlyProbesThenRecovers` |
| `failover_mode_skips_a_down_side_before_its_lease_expires` | `tests/router/routing_multipath_scheduling_test.cpp:RoutingMultipathScheduling.FailoverModeSkipsADownSideBeforeItsLeaseExpires` |
| `ordered_streams_keep_one_path_while_frames_are_in_flight` | `tests/router/routing_multipath_scheduling_test.cpp:RoutingMultipathScheduling.OrderedStreamsKeepOnePathWhileFramesAreInFlight` |
| `refusals_clock_the_drain_rate_of_an_undeclared_link` | `tests/router/routing_multipath_scheduling_test.cpp:RoutingMultipathScheduling.RefusalsClockTheDrainRateOfAnUndeclaredLink` |
| `link_estimates_are_declared_and_reported` | `tests/router/routing_multipath_scheduling_test.cpp:RoutingMultipathScheduling.LinkEstimatesAreDeclaredAndReported` |

### `src/tests/multipath_sim.rs`

| upstream test | C++ port |
| --- | --- |
| `ordered_bursts_over_two_paths_arrive_in_order_at_fast_path_latency` | `tests/router/routing_multipath_sim_test.cpp:RoutingMultipathSimRegressions.OrderedBurstsOverTwoPathsArriveInOrderAtFastPathLatency` |
| `ordered_failover_delivers_everything_once_in_order` | `tests/router/routing_multipath_sim_test.cpp:RoutingMultipathSimRegressions.OrderedFailoverDeliversEverythingOnceInOrder` |
| `unordered_failover_with_declared_links_recovers_quickly` | `tests/router/routing_multipath_sim_test.cpp:RoutingMultipathSimRegressions.UnorderedFailoverWithDeclaredLinksRecoversQuickly` |
| `urgent_frames_stay_fast_under_ordered_failover_load` | `tests/router/routing_multipath_sim_test.cpp:RoutingMultipathSimRegressions.UrgentFramesStayFastUnderOrderedFailoverLoad` |
| `fec_on_lossy_radio_with_multipath_failover` | `tests/router/routing_multipath_sim_test.cpp:RoutingMultipathSim.FecOnLossyRadioWithMultipathFailover` |
| `hop_acks_and_receipts_teach_link_and_board_latency` | `tests/router/routing_multipath_sim_test.cpp:RoutingMultipathSim.HopAcksAndReceiptsTeachLinkAndBoardLatency` |

### `src/tests/network_control_receipt_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `request_policy_is_exact_and_keeps_get_schema_values_and_application_ordering` | `tests/router/reliable_network_control_receipt_test.cpp:ReliableNetworkControlReceipt.RequestPolicyIsExactAndKeepsGetSchemaValuesAndApplicationOrdering`<br>`tests/router/rx_network_control_receipt_test.cpp:RxNetworkControlReceipt.RequestPolicyIsExactAndKeepsGetSchemaValuesAndApplicationOrdering` |
| `lost_get_and_lost_receipt_retry_same_original_without_restamping_cached_value` | `tests/router/reliable_network_control_receipt_test.cpp:ReliableNetworkControlReceipt.LostGetAndLostReceiptRetrySameOriginalWithoutRestampingCachedValue`<br>`tests/router/rx_network_control_receipt_test.cpp:RxNetworkControlReceipt.LostGetAndLostReceiptRetrySameOriginalWithoutRestampingCachedValue` |
| `two_get_publishers_same_seq_retire_only_their_own_original` | `tests/router/reliable_network_control_receipt_test.cpp:ReliableNetworkControlReceipt.TwoGetPublishersSameSeqRetireOnlyTheirOwnOriginal`<br>`tests/router/rx_network_control_receipt_test.cpp:RxNetworkControlReceipt.TwoGetPublishersSameSeqRetireOnlyTheirOwnOriginal` |
| `malformed_self_get_and_schema_never_receive_bound_receipts` | `tests/router/reliable_network_control_receipt_test.cpp:ReliableNetworkControlReceipt.MalformedSelfGetAndSchemaNeverReceiveBoundReceipts`<br>`tests/router/rx_network_control_receipt_test.cpp:RxNetworkControlReceipt.MalformedSelfGetAndSchemaNeverReceiveBoundReceipts` |
| `read_only_get_requires_forward_admission_and_does_not_invent_a_value` | `tests/router/reliable_network_control_receipt_test.cpp:ReliableNetworkControlReceipt.ReadOnlyGetRequiresForwardAdmissionAndDoesNotInventAValue`<br>`tests/router/rx_network_control_receipt_test.cpp:RxNetworkControlReceipt.ReadOnlyGetRequiresForwardAdmissionAndDoesNotInventAValue` |
| `both_control_classes_are_charged_and_existing_configured_limit_refuses_the_second` | `tests/router/reliable_network_control_receipt_test.cpp:ReliableNetworkControlReceipt.BothControlClassesAreChargedAndExistingConfiguredLimitRefusesTheSecond`<br>`tests/router/rx_network_control_receipt_test.cpp:RxNetworkControlReceiptDeathTest.BothControlClassesAreChargedAndExistingConfiguredLimitRefusesTheSecond` |
| `actual_global_managed_schema_owner_survives_compaction_without_pins` | `tests/router/rx_network_control_receipt_test.cpp:RxNetworkControlReceipt.ActualGlobalManagedSchemaOwnerSurvivesCompactionWithoutPins` |
| `managed_owner_comparison_is_identity_not_equal_bytes_or_slot_number` | `tests/router/rx_network_control_receipt_test.cpp:RxNetworkControlReceipt.ManagedOwnerComparisonIsIdentityNotEqualBytesOrSlotNumber` |
| `get_reserved_token_cannot_publish_after_real_side_remove_readd` | `tests/router/reliable_network_control_receipt_test.cpp:ReliableNetworkControlReceipt.GetReservedTokenCannotPublishAfterRealSideRemoveReadd`<br>`tests/router/rx_network_control_receipt_test.cpp:RxNetworkControlReceipt.GetReservedTokenCannotPublishAfterRealSideRemoveReadd` |

### `src/tests/network_request_periodic_loss.rs`

| upstream test | C++ port |
| --- | --- |
| `actual_unreliable_radio_side_periodic_baseline_reissues_lost_requests` | `tests/router/reliable_network_request_periodic_loss_test.cpp:ReliableNetworkRequestPeriodicLoss.ActualUnreliableRadioSidePeriodicBaselineReissuesLostRequests` |

### `src/tests/own_network_variable.rs`

| upstream test | C++ port |
| --- | --- |
| `a_writer_answers_a_request_with_its_own_write_not_a_newer_report` | `tests/router/timesync_own_network_variable_test.cpp:OwnNetworkVariable.a_writer_answers_a_request_with_its_own_write_not_a_newer_report` |
| `a_writer_never_answers_with_another_senders_report` | `tests/router/timesync_own_network_variable_test.cpp:OwnNetworkVariable.a_writer_never_answers_with_another_senders_report` |
| `own_network_variable_is_the_routers_own_latest_write` | `tests/router/timesync_own_network_variable_test.cpp:OwnNetworkVariable.own_network_variable_is_the_routers_own_latest_write` |
| `a_read_only_router_keeps_its_own_sent_value_and_never_answers` | `tests/router/timesync_own_network_variable_test.cpp:OwnNetworkVariable.a_read_only_router_keeps_its_own_sent_value_and_never_answers` |

### `src/tests/p2p_address_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `p2p_service_port_delivers_http_like_payload_by_hostname_and_address` | `tests/router/p2p_address_test.cpp:P2pAddress.P2pServicePortDeliversHttpLikePayloadByHostnameAndAddress` |
| `duplicate_dynamic_addresses_are_shifted_and_reported` | `tests/router/p2p_address_test.cpp:P2pAddress.DuplicateDynamicAddressesAreShiftedAndReported` |
| `static_address_beats_dynamic_and_duplicate_static_older_wins` | `tests/router/p2p_address_test.cpp:P2pAddress.StaticAddressBeatsDynamicAndDuplicateStaticOlderWins` |
| `duplicate_hostnames_are_renamed_and_hostname_p2p_uses_discovered_name` | `tests/router/p2p_address_test.cpp:P2pAddress.DuplicateHostnamesAreRenamedAndHostnameP2pUsesDiscoveredName` |
| `p2p_stream_connects_sends_and_closes_without_datagram_delivery` | `tests/router/p2p_address_test.cpp:P2pAddress.P2pStreamConnectsSendsAndClosesWithoutDatagramDelivery` |

### `src/tests/p2p_stream_busy_order.rs`

| upstream test | C++ port |
| --- | --- |
| `p2p_stream_keeps_send_order_across_threads_when_side_busy` | `tests/router/p2p_stream_busy_order_test.cpp:P2pStreamBusyOrder.P2pStreamKeepsSendOrderAcrossThreadsWhenSideBusy` |
| `p2p_stream_keeps_send_order_across_threads_when_side_busy_repeated` | `tests/router/p2p_stream_busy_order_test.cpp:P2pStreamBusyOrder.P2pStreamKeepsSendOrderAcrossThreadsWhenSideBusyRepeated` |
| `p2p_stream_keeps_send_order_when_side_refuses_the_retry` | `tests/router/p2p_stream_busy_order_test.cpp:P2pStreamBusyOrder.P2pStreamKeepsSendOrderWhenSideRefusesTheRetry` |
| `p2p_stream_direct_send_follows_queued_prepared_frame` | `tests/router/p2p_stream_busy_order_test.cpp:P2pStreamBusyOrder.P2pStreamDirectSendFollowsQueuedPreparedFrame` |

### `src/tests/packed_offer_sharing_trace.rs`

| upstream test | C++ port |
| --- | --- |
| `four_actual_paths_preserve_callback_bytes_clock_reads_and_statistics` | `tests/router/tx_packed_offer_sharing_trace_test.cpp:TxPackedOfferSharingTrace.FourActualPathsPreserveCallbackBytesClockReadsAndStatistics` |

### `src/tests/payload_codec_negotiation.rs`

| upstream test | C++ port |
| --- | --- |
| `unknown_or_legacy_peer_requires_decodable_plain_payload_for_packet_and_packed_inputs` | `tests/router/tx_payload_codec_negotiation_test.cpp:TxPayloadCodecNegotiation.UnknownOrLegacyPeerRequiresDecodablePlainPayloadForPacketAndPackedInputs` |
| `one_capable_announcer_cannot_enable_compression_for_an_entire_shared_bus` | `tests/router/tx_payload_codec_negotiation_test.cpp:TxPayloadCodecNegotiation.OneCapableAnnouncerCannotEnableCompressionForAnEntireSharedBus` |
| `warm_prepacked_data_must_follow_a_receiver_capability_downgrade` | `tests/router/tx_payload_codec_negotiation_test.cpp:TxPayloadCodecNegotiation.WarmPrepackedDataMustFollowAReceiverCapabilityDowngrade` |
| `reliable_replay_retains_raw_canonical_data_and_preserves_sequence_on_downgrade` | `tests/router/tx_payload_codec_negotiation_test.cpp:TxPayloadCodecNegotiation.ReliableReplayRetainsRawCanonicalDataAndPreservesSequenceOnDowngrade` |
| `newly_sealed_router_payload_has_raw_inner_and_opaque_downgrade_is_explicit` | `tests/router/tx_payload_codec_negotiation_test.cpp:TxPayloadCodecNegotiation.NewlySealedRouterPayloadHasRawInnerAndOpaqueDowngradeIsExplicit` |
| `required_downgrade_reserves_expanded_queue_credit_before_handler_dispatch` | `tests/router/tx_payload_codec_negotiation_test.cpp:TxPayloadCodecNegotiation.RequiredDowngradeReservesExpandedQueueCreditBeforeHandlerDispatch` |
| `optional_codec_ledger_is_discarded_before_required_route_admission` | `tests/router/tx_payload_codec_negotiation_test.cpp:TxPayloadCodecNegotiation.OptionalCodecLedgerIsDiscardedBeforeRequiredRouteAdmission` |
| `optional_codec_ledger_cannot_block_required_runtime_schema_growth` | `tests/router/tx_payload_codec_negotiation_test.cpp:TxPayloadCodecNegotiation.OptionalCodecLedgerCannotBlockRequiredRuntimeSchemaGrowth` |
| `required_schema_workspace_retries_only_after_positive_codec_reclaim` | `tests/router/tx_payload_codec_negotiation_test.cpp:TxPayloadCodecNegotiation.RequiredSchemaWorkspaceRetriesOnlyAfterPositiveCodecReclaim` |

### `src/tests/payload_codec_relay.rs`

| upstream test | C++ port |
| --- | --- |
| `packed_forwarding_and_reliable_replay_follow_side_capabilities` | `tests/router/relay_payload_codec_test.cpp:RelayPayloadCodec.PackedForwardingAndReliableReplayFollowSideCapabilities` |
| `optional_codec_ledger_is_reclaimed_before_relay_route_admission` | `tests/router/relay_payload_codec_test.cpp:RelayPayloadCodec.OptionalCodecLedgerIsReclaimedBeforeRelayRouteAdmission` |

### `src/tests/peer_record_footprint.rs`

| upstream test | C++ port |
| --- | --- |
| `failed_discovery_working_copy_keeps_every_original_announcer` | `tests/router/routing_peer_record_footprint_test.cpp:RoutingPeerRecordFootprint.FailedDiscoveryWorkingCopyKeepsEveryOriginalAnnouncer` |
| `cold_peer_refusal_precedes_hostname_conflict_and_warm_refresh_reuses_record` | `tests/router/routing_peer_record_footprint_test.cpp:RoutingPeerRecordFootprint.ColdPeerRefusalPrecedesHostnameConflictAndWarmRefreshReusesRecord` |
| `timesync_announce_stages_all_three_peer_records_before_commit` | `tests/router/routing_peer_record_footprint_test.cpp:RoutingPeerRecordFootprint.TimesyncAnnounceStagesAllThreePeerRecordsBeforeCommit` |
| `local_time_fragment_refusal_preserves_the_previous_full_reading` | `tests/router/routing_peer_record_footprint_test.cpp:RoutingPeerRecordFootprint.LocalTimeFragmentRefusalPreservesThePreviousFullReading` |
| `refused_cold_address_record_does_not_publish_its_discovery_route` | `tests/router/routing_peer_record_footprint_test.cpp:RoutingPeerRecordFootprint.RefusedColdAddressRecordDoesNotPublishItsDiscoveryRoute` |
| `relay_conflict_reserves_missing_local_record_before_identity_changes` | `tests/router/routing_peer_record_footprint_test.cpp:RoutingPeerRecordFootprint.RelayConflictReservesMissingLocalRecordBeforeIdentityChanges` |
| `leave_snapshot_record_refusal_preserves_every_route` | `tests/router/routing_peer_record_footprint_test.cpp:RoutingPeerRecordFootprint.LeaveSnapshotRecordRefusalPreservesEveryRoute` |

### `src/tests/pending_type_metadata.rs`

| upstream test | C++ port |
| --- | --- |
| `retained_packed_owner_has_exact_logical_type_without_materialization` | `tests/router/tx_pending_type_metadata_test.cpp:TxPendingTypeMetadata.RetainedPackedOwnerHasExactLogicalTypeWithoutMaterialization` |
| `cached_e2e_replay_unknown_metadata_and_active_guard_remain_conservative` | `tests/router/tx_pending_type_metadata_test.cpp:TxPendingTypeMetadata.CachedE2eReplayUnknownMetadataAndActiveGuardRemainConservative` |
| `cached_type_native_record_growth_is_fully_charged` | `tests/router/tx_pending_type_metadata_test.cpp:TxPendingTypeMetadata.CachedTypeNativeRecordGrowthIsFullyCharged` |
| `retained_packed_stop_owner_is_not_hidden` | `tests/router/tx_pending_type_metadata_test.cpp:TxPendingTypeMetadata.RetainedPackedStopOwnerIsNotHidden` |
| `incremental_cache_budget_is_reserved_transactionally_and_released_on_receipt` | `tests/router/tx_pending_type_metadata_test.cpp:TxPendingTypeMetadata.IncrementalCacheBudgetIsReservedTransactionallyAndReleasedOnReceipt` |

### `src/tests/physical_hop_witness.rs`

| upstream test | C++ port |
| --- | --- |
| `forwarded_logical_addresses_do_not_disable_point_to_point_ordered_ack` | `tests/router/reliable_physical_hop_witness_test.cpp:ReliablePhysicalHopWitness.ForwardedLogicalAddressesDoNotDisablePointToPointOrderedAck` |
| `actual_peer_layout` | not ported: only prints Rust's size_of/align_of of DiscoverySenderState (no assertion; C++ layout sizes are not Rust's). |
| `genuine_nonforwardable_peers_and_zero_clock_remain_shared` | `tests/router/reliable_physical_hop_witness_test.cpp:ReliablePhysicalHopWitness.GenuineNonforwardablePeersAndZeroClockRemainShared` |
| `logical_address_flood_cannot_keep_expired_physical_peer_shared` | `tests/router/reliable_physical_hop_witness_test.cpp:ReliablePhysicalHopWitness.LogicalAddressFloodCannotKeepExpiredPhysicalPeerShared` |
| `validated_topology_full_retained_and_packed_fastpath_renew_same_peer` | `tests/router/reliable_physical_hop_witness_test.cpp:ReliablePhysicalHopWitness.ValidatedTopologyFullRetainedAndPackedFastpathRenewSamePeer` |
| `malformed_crc_schema_and_generic_liveness_cannot_renew_physical_age` | `tests/router/reliable_physical_hop_witness_test.cpp:ReliablePhysicalHopWitness.MalformedCrcSchemaAndGenericLivenessCannotRenewPhysicalAge` |
| `physical_clock_wrap_and_numeric_alias_never_use_zero_sentinel` | `tests/router/reliable_physical_hop_witness_test.cpp:ReliablePhysicalHopWitness.PhysicalClockWrapAndNumericAliasNeverUseZeroSentinel` |
| `cold_numeric_hop_witness_survives_actual_address_identity_resolution` | `tests/router/reliable_physical_hop_witness_test.cpp:ReliablePhysicalHopWitness.ColdNumericHopWitnessSurvivesActualAddressIdentityResolution` |
| `actual_canonical_hop_refresh_cannot_double_count_one_numeric_owner` | `tests/router/reliable_physical_hop_witness_test.cpp:ReliablePhysicalHopWitness.ActualCanonicalHopRefreshCannotDoubleCountOneNumericOwner` |
| `wrong_source_does_not_migrate_and_real_address_does_not_extend_ttl` | `tests/router/reliable_physical_hop_witness_test.cpp:ReliablePhysicalHopWitness.WrongSourceDoesNotMigrateAndRealAddressDoesNotExtendTtl` |
| `stale_side_owner_cannot_migrate_new_sides_physical_evidence` | `tests/router/reliable_physical_hop_witness_test.cpp:ReliablePhysicalHopWitness.StaleSideOwnerCannotMigrateNewSidesPhysicalEvidence` |
| `newer_canonical_observation_survives_old_address_capture` | `tests/router/reliable_physical_hop_witness_test.cpp:ReliablePhysicalHopWitness.NewerCanonicalObservationSurvivesOldAddressCapture` |
| `competing_known_address_owner_keeps_conservative_numeric_guard` | `tests/router/reliable_physical_hop_witness_test.cpp:ReliablePhysicalHopWitness.CompetingKnownAddressOwnerKeepsConservativeNumericGuard` |

### `src/tests/plain_transit_differential.rs`

| upstream test | C++ port |
| --- | --- |
| `plain_transit_matches_the_general_path_over_random_traffic_and_policy` | `tests/router/routing_plain_transit_differential_test.cpp:RoutingPlainTransitDifferential.PlainTransitMatchesTheGeneralPathOverRandomTrafficAndPolicy` |

### `src/tests/proxy_upstream_receipt.rs`

| upstream test | C++ port |
| --- | --- |
| `silent_downstream_owner_is_the_proxys_exhaustion_not_the_publishers` | `tests/router/reliable_proxy_upstream_receipt_test.cpp:ReliableProxyUpstreamReceipt.SilentDownstreamOwnerIsTheProxysExhaustionNotThePublishers` |
| `lost_upstream_receipts_are_the_segment_proxys_failure_not_the_publishers` | `tests/router/reliable_proxy_upstream_receipt_test.cpp:ReliableProxyUpstreamReceipt.LostUpstreamReceiptsAreTheSegmentProxysFailureNotThePublishers` |
| `duplicate_on_the_original_side_is_acknowledged_again` | `tests/router/reliable_proxy_upstream_receipt_test.cpp:ReliableProxyUpstreamReceipt.DuplicateOnTheOriginalSideIsAcknowledgedAgain` |
| `a_duplicate_on_another_side_is_receipted_back_on_that_side` | `tests/router/reliable_proxy_upstream_receipt_test.cpp:ReliableProxyUpstreamReceipt.ADuplicateOnAnotherSideIsReceiptedBackOnThatSide` |

### `src/tests/queued_producer_maintenance_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `queued_publication_defers_discovery_to_worker_maintenance` | `tests/router/tx_queued_producer_maintenance_test.cpp:TxQueuedProducerMaintenance.QueuedPublicationDefersDiscoveryToWorkerMaintenance` |

### `src/tests/queued_schema_identity_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `inline_and_large_typed_publications_share_headers_and_keep_le_bytes` | `tests/router/routing_queued_schema_identity_test.cpp:RoutingQueuedSchemaIdentity.InlineAndLargeTypedPublicationsShareHeadersAndKeepLeBytes` |
| `queue_accounting_reports_live_cost_without_draining_or_pinning` | `tests/router/routing_queued_schema_identity_test.cpp:RoutingQueuedSchemaIdentity.QueueAccountingReportsLiveCostWithoutDrainingOrPinning` |
| `repeated_schema_preserves_partial_transfer_but_updates_and_other_sides_do_not_coalesce` | `tests/router/routing_queued_schema_identity_test.cpp:RoutingQueuedSchemaIdentity.RepeatedSchemaPreservesPartialTransferButUpdatesAndOtherSidesDoNotCoalesce` |
| `repeated_announcements_complete_one_fragment_per_dispatch` | `tests/router/routing_queued_schema_identity_test.cpp:RoutingQueuedSchemaIdentity.RepeatedAnnouncementsCompleteOneFragmentPerDispatch` |
| `schema_receipt_resolves_assigned_numeric_address_without_adding_peers` | `tests/router/routing_queued_schema_identity_test.cpp:RoutingQueuedSchemaIdentity.SchemaReceiptResolvesAssignedNumericAddressWithoutAddingPeers` |
| `busy_handler_returns_after_one_attempt_and_other_errors_keep_retry_budget` | `tests/router/routing_queued_schema_identity_test.cpp:RoutingQueuedSchemaIdentity.BusyHandlerReturnsAfterOneAttemptAndOtherErrorsKeepRetryBudget` |
| `rejected_first_template_frame_is_retried_self_describing` | `tests/router/routing_queued_schema_identity_test.cpp:RoutingQueuedSchemaIdentity.RejectedFirstTemplateFrameIsRetriedSelfDescribing` |
| `already_queued_receipt_precedes_ordered_retry_exhaustion` | `tests/router/routing_queued_schema_identity_test.cpp:RoutingQueuedSchemaIdentity.AlreadyQueuedReceiptPrecedesOrderedRetryExhaustion` |
| `embedded_gateway_receipt_with_numeric_sender_clears_host_pending_owner` | `tests/router/routing_queued_schema_identity_test.cpp:RoutingQueuedSchemaIdentity.EmbeddedGatewayReceiptWithNumericSenderClearsHostPendingOwner` |
| `frozen_delivery_contract_bypasses_dictionary_even_for_best_effort_schema` | `tests/router/routing_queued_schema_identity_test.cpp:RoutingQueuedSchemaIdentity.FrozenDeliveryContractBypassesDictionaryEvenForBestEffortSchema` |
| `managed_receive_queues_keep_service_priority_with_low_schema_priority` | `tests/router/routing_queued_schema_identity_test.cpp:RoutingQueuedSchemaIdentity.ManagedReceiveQueuesKeepServicePriorityWithLowSchemaPriority` |
| `managed_value_keeps_service_priority_after_side_backpressure` | `tests/router/routing_queued_schema_identity_test.cpp:RoutingQueuedSchemaIdentity.ManagedValueKeepsServicePriorityAfterSideBackpressure` |
| `receipt_budget_does_not_starve_transmit` | `tests/router/routing_queued_schema_identity_test.cpp:RoutingQueuedSchemaIdentity.ReceiptBudgetDoesNotStarveTransmit` |
| `receipt_budget_does_not_starve_bulk_transmit` | `tests/router/routing_queued_schema_identity_test.cpp:RoutingQueuedSchemaIdentity.ReceiptBudgetDoesNotStarveBulkTransmit` |

### `src/tests/radio_trace_decoder.rs`

| upstream test | C++ port |
| --- | --- |
| `decode_capture` (`#[ignore]`) | `tests/router/routing_radio_trace_decoder_test.cpp:RoutingRadioTraceDecoder.DISABLED_DecodeCapture` |
| `capture_argument_pair_selects_fixture_only_when_both_are_absent` | `tests/router/routing_radio_trace_decoder_test.cpp:RoutingRadioTraceDecoder.CaptureArgumentPairSelectsFixtureOnlyWhenBothAreAbsent` |
| `exact_side_codec_reconstructs_bootstrap_chunks_and_compact_followup` | `tests/router/routing_radio_trace_decoder_test.cpp:RoutingRadioTraceDecoder.ExactSideCodecReconstructsBootstrapChunksAndCompactFollowup` |
| `timesync_metadata_uses_actual_packet_builder_and_payload_decoder` | `tests/router/routing_radio_trace_decoder_test.cpp:RoutingRadioTraceDecoder.TimesyncMetadataUsesActualPacketBuilderAndPayloadDecoder` |
| `codec_replay_clock_never_reverses_or_reorders_raw_capture_times` | `tests/router/routing_radio_trace_decoder_test.cpp:RoutingRadioTraceDecoder.CodecReplayClockNeverReversesOrReordersRawCaptureTimes` |

### `src/tests/relay_ack_recovery.rs`

| upstream test | C++ port |
| --- | --- |
| `compact_ack_uses_frozen_owner_and_returns_after_cache_churn` | `tests/router/relay_ack_recovery_test.cpp:RelayAckRecovery.CompactAckUsesFrozenOwnerAndReturnsAfterCacheChurn` |
| `reliable_data_retry_survives_return_route_cache_churn` | `tests/router/relay_ack_recovery_test.cpp:RelayAckRecovery.ReliableDataRetrySurvivesReturnRouteCacheChurn` |
| `origin_stamped_retry_survives_return_route_cache_churn` | `tests/router/relay_ack_recovery_test.cpp:RelayAckRecovery.OriginStampedRetrySurvivesReturnRouteCacheChurn` |

### `src/tests/relay_ack_split_horizon.rs`

| upstream test | C++ port |
| --- | --- |
| `named_receipts_do_not_escape_the_publishers_ingress_segment` | `tests/router/relay_ack_split_horizon_test.cpp:RelayAckSplitHorizon.NamedReceiptsDoNotEscapeThePublishersIngressSegment` |

### `src/tests/relay_control_priority.rs`

| upstream test | C++ port |
| --- | --- |
| `frozen_owner_controls_remain_canonical_across_relay_transport` | `tests/router/relay_control_priority_test.cpp:RelayControlPriority.FrozenOwnerControlsRemainCanonicalAcrossRelayTransport` |
| `relay_backpressure_retains_the_original_queue_priority` | `tests/router/relay_control_priority_test.cpp:RelayControlPriority.RelayBackpressureRetainsTheOriginalQueuePriority` |
| `relay_retains_original_return_side_for_echoes_but_allows_disabled_side_failover` | `tests/router/relay_control_priority_test.cpp:RelayControlPriority.RelayRetainsOriginalReturnSideForEchoesButAllowsDisabledSideFailover` |
| `relay_queued_receipt_keeps_its_destination_after_return_cache_churn` | `tests/router/relay_control_priority_test.cpp:RelayControlPriority.RelayQueuedReceiptKeepsItsDestinationAfterReturnCacheChurn` |

### `src/tests/relay_legacy_contracts.rs`

| upstream test | C++ port |
| --- | --- |
| `compact_loss_and_reordering_preserve_packet_identity` | `tests/router/relay_legacy_contracts_test.cpp:RelayLegacyContracts.CompactLossAndReorderingPreservePacketIdentity` |
| `relay_preserves_compact_routes_without_inventing_endpoint_ownership` | `tests/router/relay_legacy_contracts_test.cpp:RelayLegacyContracts.RelayPreservesCompactRoutesWithoutInventingEndpointOwnership` |
| `relay_discovery_reclaims_telemetry_without_discarding_controls` | `tests/router/relay_legacy_contracts_test.cpp:RelayLegacyContracts.RelayDiscoveryReclaimsTelemetryWithoutDiscardingControls` |
| `cow_discovery_rejected_growth_keeps_original_graph_and_routes` | `tests/router/relay_legacy_contracts_test.cpp:RelayLegacyContracts.CowDiscoveryRejectedGrowthKeepsOriginalGraphAndRoutes` |
| `retained_slow_report_cannot_starve_behind_continuous_fast_data` | `tests/router/relay_legacy_contracts_test.cpp:RelayLegacyContracts.RetainedSlowReportCannotStarveBehindContinuousFastData` |

### `src/tests/relay_legacy_contracts/bounded_fair_queue_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `small_canonical_reports_survive_fast_senders_fixed_ring_bursts` | `tests/router/relay_bounded_fair_queue_test.cpp:RelayBoundedFairQueue.SmallCanonicalReportsSurviveFastSendersFixedRingBursts` |
| `slow_stream_survives_same_board_fast_stream_bursts` | `tests/router/relay_bounded_fair_queue_test.cpp:RelayBoundedFairQueue.SlowStreamSurvivesSameBoardFastStreamBursts` |
| `fast_producer_preserves_slow_reports_at_each_queue_boundary` | `tests/router/relay_bounded_fair_queue_test.cpp:RelayBoundedFairQueue.FastProducerPreservesSlowReportsAtEachQueueBoundary` |

### `src/tests/relay_legacy_contracts/frozen_control_delivery_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `foreign_frozen_control_retains_priority_and_full_reserved_admission` | `tests/router/relay_frozen_control_delivery_test.cpp:RelayFrozenControlDelivery.ForeignFrozenControlRetainsPriorityAndFullReservedAdmission` |
| `best_effort_schema_frozen_contract_retries_through_standalone_relay` | `tests/router/relay_frozen_control_delivery_test.cpp:RelayFrozenControlDelivery.BestEffortSchemaFrozenContractRetriesThroughStandaloneRelay` |

### `src/tests/relay_legacy_contracts/queued_schema_identity_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `repeated_schema_preserves_partial_transfer_but_updates_and_other_sides_do_not_coalesce` | `tests/router/relay_queued_schema_identity_test.cpp:RelayQueuedSchemaIdentity.RepeatedSchemaPreservesPartialTransferButUpdatesAndOtherSidesDoNotCoalesce` |
| `repeated_announcements_complete_one_fragment_per_dispatch` | `tests/router/relay_queued_schema_identity_test.cpp:RelayQueuedSchemaIdentity.RepeatedAnnouncementsCompleteOneFragmentPerDispatch` |
| `schema_receipt_resolves_assigned_numeric_address_without_adding_peers` | `tests/router/relay_queued_schema_identity_test.cpp:RelayQueuedSchemaIdentity.SchemaReceiptResolvesAssignedNumericAddressWithoutAddingPeers` |

### `src/tests/relay_managed_burst.rs`

| upstream test | C++ port |
| --- | --- |
| `burst_one_second_apart_reaches_every_bus_node` | `tests/router/relay_managed_burst_test.cpp:RelayManagedBurst.BurstOneSecondApartReachesEveryBusNode` |
| `burst_hundred_ms_apart_reaches_every_bus_node` | `tests/router/relay_managed_burst_test.cpp:RelayManagedBurst.BurstHundredMsApartReachesEveryBusNode` |
| `burst_five_seconds_apart_reaches_every_bus_node` | `tests/router/relay_managed_burst_test.cpp:RelayManagedBurst.BurstFiveSecondsApartReachesEveryBusNode` |
| `repeated_value_burst_one_second_apart_reaches_every_bus_node` | `tests/router/relay_managed_burst_test.cpp:RelayManagedBurst.RepeatedValueBurstOneSecondApartReachesEveryBusNode` |
| `burst_one_second_apart_with_a_quiet_bus_node_reaches_the_others` | `tests/router/relay_managed_burst_test.cpp:RelayManagedBurst.BurstOneSecondApartWithAQuietBusNodeReachesTheOthers` |
| `burst_hundred_ms_apart_with_a_quiet_bus_node_reaches_the_others` | `tests/router/relay_managed_burst_test.cpp:RelayManagedBurst.BurstHundredMsApartWithAQuietBusNodeReachesTheOthers` |

### `src/tests/relay_reliable_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `relay_reliable_seq_advances_with_ack` | `tests/router/relay_reliable_test.cpp:RelayReliable.RelayReliableSeqAdvancesWithAck` |
| `relay_reliable_retransmit_across_chain_preserves_order` | `tests/router/relay_reliable_test.cpp:RelayReliable.RelayReliableRetransmitAcrossChainPreservesOrder` |
| `relay_reliable_reorders_out_of_order_frames` | `tests/router/relay_reliable_test.cpp:RelayReliable.RelayReliableReordersOutOfOrderFrames` |
| `relay_reliable_sender_does_not_block_while_waiting_for_ack` | `tests/router/relay_reliable_test.cpp:RelayReliable.RelayReliableSenderDoesNotBlockWhileWaitingForAck` |

### `src/tests/relay_restart_transport/chunks_and_templates.rs`

| upstream test | C++ port |
| --- | --- |
| `relay_chunk_identity_and_loss_are_bounded` | `tests/router/relay_restart_chunks_and_templates_test.cpp:RelayRestartChunksAndTemplates.RelayChunkIdentityAndLossAreBounded` |
| `unacknowledged_schema_does_not_silence_relay_liveness` | `tests/router/relay_restart_chunks_and_templates_test.cpp:RelayRestartChunksAndTemplates.UnacknowledgedSchemaDoesNotSilenceRelayLiveness` |
| `zero_template_capacity_does_not_retain_timestamp_entries` | `tests/router/relay_restart_chunks_and_templates_test.cpp:RelayRestartChunksAndTemplates.ZeroTemplateCapacityDoesNotRetainTimestampEntries` |
| `reliable_control_survives_a_missing_compact_dictionary` | `tests/router/relay_restart_chunks_and_templates_test.cpp:RelayRestartChunksAndTemplates.ReliableControlSurvivesAMissingCompactDictionary` |
| `restarting_peer_refreshes_relay_application_headers_without_erasing_rx` | `tests/router/relay_restart_chunks_and_templates_test.cpp:RelayRestartChunksAndTemplates.RestartingPeerRefreshesRelayApplicationHeadersWithoutErasingRx` |
| `queue_service_expires_incomplete_transfers_without_new_fragments` | `tests/router/relay_restart_chunks_and_templates_test.cpp:RelayRestartChunksAndTemplates.QueueServiceExpiresIncompleteTransfersWithoutNewFragments` |

### `src/tests/relay_restart_transport/headroom_and_tx_service.rs`

| upstream test | C++ port |
| --- | --- |
| `schema_reclaims_queued_data_before_refusing_update` | `tests/router/relay_restart_headroom_and_tx_service_test.cpp:RelayRestartHeadroomAndTxService.SchemaReclaimsQueuedDataBeforeRefusingUpdate` |
| `keepalive_fits_reserved_control_headroom` | `tests/router/relay_restart_headroom_and_tx_service_test.cpp:RelayRestartHeadroomAndTxService.KeepaliveFitsReservedControlHeadroom` |
| `relay_busy_transport_retains_work_and_services_healthy_side` | `tests/router/relay_restart_headroom_and_tx_service_test.cpp:RelayRestartHeadroomAndTxService.RelayBusyTransportRetainsWorkAndServicesHealthySide` |
| `rejected_first_template_frame_is_retried_self_describing` | `tests/router/relay_restart_headroom_and_tx_service_test.cpp:RelayRestartHeadroomAndTxService.RejectedFirstTemplateFrameIsRetriedSelfDescribing` |
| `relay_tx_service_consumes_queued_receipt_before_retry` | `tests/router/relay_restart_headroom_and_tx_service_test.cpp:RelayRestartHeadroomAndTxService.RelayTxServiceConsumesQueuedReceiptBeforeRetry` |
| `receipt_budget_does_not_starve_transmit` | `tests/router/relay_restart_headroom_and_tx_service_test.cpp:RelayRestartHeadroomAndTxService.ReceiptBudgetDoesNotStarveTransmit` |

### `src/tests/relay_restart_transport/liveness.rs`

| upstream test | C++ port |
| --- | --- |
| `stable_network_sends_liveness_without_periodic_route_or_schema_refresh` | `tests/router/relay_restart_liveness_test.cpp:RelayRestartLiveness.StableNetworkSendsLivenessWithoutPeriodicRouteOrSchemaRefresh` |
| `ordinary_native_and_packed_traffic_renew_only_the_matching_peer` | `tests/router/relay_restart_liveness_test.cpp:RelayRestartLiveness.OrdinaryNativeAndPackedTrafficRenewOnlyTheMatchingPeer` |
| `delayed_liveness_send_does_not_cause_an_immediate_refresh_burst` | `tests/router/relay_restart_liveness_test.cpp:RelayRestartLiveness.DelayedLivenessSendDoesNotCauseAnImmediateRefreshBurst` |
| `compact_frames_refresh_live_peer_at_ingress_without_dispatch` | `tests/router/relay_restart_liveness_test.cpp:RelayRestartLiveness.CompactFramesRefreshLivePeerAtIngressWithoutDispatch` |
| `stable_noop_poll_does_not_reserve_scratch_or_shed_data` | `tests/router/relay_restart_liveness_test.cpp:RelayRestartLiveness.StableNoopPollDoesNotReserveScratchOrShedData` |

### `src/tests/relay_restart_transport/memory_pressure.rs`

| upstream test | C++ port |
| --- | --- |
| `wrapped_acks_use_reserved_headroom_during_memory_pressure` | `tests/router/relay_restart_memory_pressure_test.cpp:RelayRestartMemoryPressure.WrappedAcksUseReservedHeadroomDuringMemoryPressure` |
| `short_budget_still_dispatches_retained_relay_tx` | `tests/router/relay_restart_memory_pressure_test.cpp:RelayRestartMemoryPressure.ShortBudgetStillDispatchesRetainedRelayTx` |
| `malformed_discovery_preserves_retained_relay_routes` | `tests/router/relay_restart_memory_pressure_test.cpp:RelayRestartMemoryPressure.MalformedDiscoveryPreservesRetainedRelayRoutes` |
| `discovery_growth_drops_telemetry_before_live_routes` | `tests/router/relay_restart_memory_pressure_test.cpp:RelayRestartMemoryPressure.DiscoveryGrowthDropsTelemetryBeforeLiveRoutes` |
| `incoming_relay_packet_cannot_evict_the_only_live_route` | `tests/router/relay_restart_memory_pressure_test.cpp:RelayRestartMemoryPressure.IncomingRelayPacketCannotEvictTheOnlyLiveRoute` |
| `known_discovery_survives_snapshot_memory_pressure` | `tests/router/relay_restart_memory_pressure_test.cpp:RelayRestartMemoryPressure.KnownDiscoverySurvivesSnapshotMemoryPressure` |
| `compact_address_bootstrap_survives_full_snapshot_refusal` | `tests/router/relay_restart_memory_pressure_test.cpp:RelayRestartMemoryPressure.CompactAddressBootstrapSurvivesFullSnapshotRefusal` |
| `chunked_schema_resumes_after_transport_backpressure` | `tests/router/relay_restart_memory_pressure_test.cpp:RelayRestartMemoryPressure.ChunkedSchemaResumesAfterTransportBackpressure` |
| `new_peer_and_schema_cannot_evict_existing_routes` | `tests/router/relay_restart_memory_pressure_test.cpp:RelayRestartMemoryPressure.NewPeerAndSchemaCannotEvictExistingRoutes` |

### `src/tests/relay_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `relay_routes_targeted_status_to_a_direct_discovery_address_announcer` | `tests/router/p2p_relay_test.cpp:P2pRelay.RoutesTargetedStatusToADirectDiscoveryAddressAnnouncer` |
| `relay_packed_side_chunking_reassembles_for_fixed_size_links` | `tests/router/p2p_relay_test.cpp:P2pRelay.PackedSideChunkingReassemblesForFixedSizeLinks` |
| `relay_packed_side_templates_preserve_absolute_unchanged_timestamps` | `tests/router/p2p_relay_test.cpp:P2pRelay.PackedSideTemplatesPreserveAbsoluteUnchangedTimestamps` |
| `relay_basic_fan_out` | `tests/router/p2p_relay_test.cpp:P2pRelay.BasicFanOut` |
| `relay_invalid_side_id_returns_error` | `tests/router/p2p_relay_test.cpp:P2pRelay.InvalidSideIdReturnsError` |
| `relay_clear_queues_drops_pending_work` | `tests/router/p2p_relay_test.cpp:P2pRelay.ClearQueuesDropsPendingWork` |
| `relay_timeout_limits_work_per_call` | `tests/router/p2p_relay_test.cpp:P2pRelay.TimeoutLimitsWorkPerCall` |
| `relay_concurrent_rx_is_thread_safe` | `tests/router/p2p_relay_test.cpp:P2pRelay.ConcurrentRxIsThreadSafe` |
| `relay_side_tx_reentry_defers_recursive_queue_drains` | `tests/router/p2p_relay_test.cpp:P2pRelay.SideTxReentryDefersRecursiveQueueDrains` |
| `standalone_relay_advances_weighted_routes_once_per_publication` | `tests/router/p2p_relay_test.cpp:P2pRelay.StandaloneRelayAdvancesWeightedRoutesOncePerPublication` |
| `standalone_relay_clock_allowance_is_committed_only_after_handoff` | `tests/router/p2p_relay_test.cpp:P2pRelay.StandaloneRelayClockAllowanceIsCommittedOnlyAfterHandoff` |

### `src/tests/reliable_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `reliable_retransmit_delivers_once` | `tests/router/reliable_tests_test.cpp:ReliableTests.ReliableRetransmitDeliversOnce` |
| `immediate_rx_from_side_emits_reliable_ack_without_queue_drain` | `tests/router/reliable_tests_test.cpp:ReliableTests.ImmediateRxFromSideEmitsReliableAckWithoutQueueDrain` |
| `direct_tx_handler_failure_emits_error_without_queue_drain` | `tests/router/reliable_tests_test.cpp:ReliableTests.DirectTxHandlerFailureEmitsErrorWithoutQueueDrain` |
| `concurrent_side_tx_busy_is_queued_for_retry` | `tests/router/reliable_tests_test.cpp:ReliableTests.ConcurrentSideTxBusyIsQueuedForRetry` |
| `partial_ack_is_emitted_and_still_allows_requested_replay` | `tests/router/reliable_tests_test.cpp:ReliableTests.PartialAckIsEmittedAndStillAllowsRequestedReplay` |
| `lost_request_after_partial_ack_resumes_bounded_retransmission` | `tests/router/reliable_tests_test.cpp:ReliableTests.LostRequestAfterPartialAckResumesBoundedRetransmission` |
| `reliable_ordered_delivers_in_order` | `tests/router/reliable_tests_test.cpp:ReliableTests.ReliableOrderedDeliversInOrder` |
| `reliable_sender_does_not_block_while_waiting_for_ack` | `tests/router/reliable_tests_test.cpp:ReliableTests.ReliableSenderDoesNotBlockWhileWaitingForAck` |
| `reliable_disabled_skips_ack` | `tests/router/reliable_tests_test.cpp:ReliableTests.ReliableDisabledSkipsAck` |

### `src/tests/reliable_tx_window_backpressure.rs`

| upstream test | C++ port |
| --- | --- |
| `accepted_queued_reliable_packet_waits_for_window_credit_without_repeating_local_handler` | `tests/router/reliable_tx_window_backpressure_test.cpp:ReliableTxWindowBackpressure.AcceptedQueuedReliablePacketWaitsForWindowCreditWithoutRepeatingLocalHandler` |
| `accepted_hop_reliable_queue_waits_for_ack_credit` | `tests/router/reliable_tx_window_backpressure_test.cpp:ReliableTxWindowBackpressure.AcceptedHopReliableQueueWaitsForAckCredit` |
| `attaching_a_contract_preserves_an_existing_packet_or_packed_cohort` | `tests/router/reliable_tx_window_backpressure_test.cpp:ReliableTxWindowBackpressure.AttachingAContractPreservesAnExistingPacketOrPackedCohort` |

### `src/tests/reliable_tx_window_backpressure_relay.rs`

| upstream test | C++ port |
| --- | --- |
| `relay_accepted_hop_queue_waits_for_ack_credit` | `tests/router/relay_reliable_tx_window_backpressure_test.cpp:RelayReliableTxWindowBackpressure.RelayAcceptedHopQueueWaitsForAckCredit` |

### `src/tests/replay_ownership_relay.rs`

| upstream test | C++ port |
| --- | --- |
| `refused_relay_hop_replay_does_not_pin_queued_flag` | `tests/router/relay_replay_ownership_test.cpp:RelayReplayOwnership.RefusedRelayHopReplayDoesNotPinQueuedFlag` |
| `evicted_relay_hop_replay_does_not_pin_queued_flag` | `tests/router/relay_replay_ownership_test.cpp:RelayReplayOwnership.EvictedRelayHopReplayDoesNotPinQueuedFlag` |
| `clearing_relay_replays_releases_reservations_without_losing_retained_delivery` | `tests/router/relay_replay_ownership_test.cpp:RelayReplayOwnership.ClearingRelayReplaysReleasesReservationsWithoutLosingRetainedDelivery` |
| `disabled_relay_egress_does_not_pin_a_removed_retry_marker` | `tests/router/relay_replay_ownership_test.cpp:RelayReplayOwnership.DisabledRelayEgressDoesNotPinARemovedRetryMarker` |

### `src/tests/replay_ownership_router.rs`

| upstream test | C++ port |
| --- | --- |
| `refused_router_hop_replay_does_not_pin_queued_flag` | `tests/router/reliable_replay_ownership_router_test.cpp:ReliableReplayOwnershipRouter.RefusedRouterHopReplayDoesNotPinQueuedFlag` |
| `evicted_router_hop_replay_does_not_pin_queued_flag` | `tests/router/reliable_replay_ownership_router_test.cpp:ReliableReplayOwnershipRouter.EvictedRouterHopReplayDoesNotPinQueuedFlag` |
| `evicted_end_to_end_replay_does_not_pin_queued_flag` | `tests/router/reliable_replay_ownership_router_test.cpp:ReliableReplayOwnershipRouter.EvictedEndToEndReplayDoesNotPinQueuedFlag` |
| `ring_slot_eviction_releases_end_to_end_replay_marker` | `tests/router/reliable_replay_ownership_router_test.cpp:ReliableReplayOwnershipRouter.RingSlotEvictionReleasesEndToEndReplayMarker` |
| `evicted_timer_marker_does_not_spend_retry_budget_on_every_poll` | `tests/router/reliable_replay_ownership_router_test.cpp:ReliableReplayOwnershipRouter.EvictedTimerMarkerDoesNotSpendRetryBudgetOnEveryPoll` |
| `clearing_router_replays_releases_reservations_without_losing_retained_delivery` | `tests/router/reliable_replay_ownership_router_test.cpp:ReliableReplayOwnershipRouter.ClearingRouterReplaysReleasesReservationsWithoutLosingRetainedDelivery` |
| `disabled_router_egress_does_not_pin_a_removed_retry_marker` | `tests/router/reliable_replay_ownership_router_test.cpp:ReliableReplayOwnershipRouter.DisabledRouterEgressDoesNotPinARemovedRetryMarker` |
| `accepted_original_contract_survives_control_eviction_before_first_dispatch` | `tests/router/reliable_replay_ownership_router_test.cpp:ReliableReplayOwnershipRouter.AcceptedOriginalContractSurvivesControlEvictionBeforeFirstDispatch` |
| `control_admission_reclaims_best_effort_before_an_accepted_reliable_original` | `tests/router/reliable_replay_ownership_router_test.cpp:ReliableReplayOwnershipRouter.ControlAdmissionReclaimsBestEffortBeforeAnAcceptedReliableOriginal` |
| `shared_budget_backpressures_instead_of_discarding_the_only_reliable_owner` | `tests/router/reliable_replay_ownership_router_test.cpp:ReliableReplayOwnershipRouter.SharedBudgetBackpressuresInsteadOfDiscardingTheOnlyReliableOwner` |

### `src/tests/retry_backpressure_native/completion_tracker.rs`

| upstream test | C++ port |
| --- | --- |
| `egress_completion_audit_authoritative_local_receipt_leaves_no_completion_cache` | `tests/router/tx_retry_backpressure_native_completion_tracker_test.cpp:TxRetryBackpressureNativeCompletionTracker.EgressCompletionAuditAuthoritativeLocalReceiptLeavesNoCompletionCache` |
| `egress_completion_audit_timeout_has_same_absent_parent_and_receipt_cache` | `tests/router/tx_retry_backpressure_native_completion_tracker_test.cpp:TxRetryBackpressureNativeCompletionTracker.EgressCompletionAuditTimeoutHasSameAbsentParentAndReceiptCache` |
| `egress_completion_audit_packet_id_does_not_bind_frozen_owner_contract` | `tests/router/tx_retry_backpressure_native_completion_tracker_test.cpp:TxRetryBackpressureNativeCompletionTracker.EgressCompletionAuditPacketIdDoesNotBindFrozenOwnerContract` |
| `tracker_final_owner_retires_only_sdk_retry_after_physical_drain` | `tests/router/tx_retry_backpressure_native_completion_tracker_test.cpp:TxRetryBackpressureNativeCompletionTracker.TrackerFinalOwnerRetiresOnlySdkRetryAfterPhysicalDrain` |
| `tracker_first_unknown_and_started_retries_are_retained` | `tests/router/tx_retry_backpressure_native_completion_tracker_test.cpp:TxRetryBackpressureNativeCompletionTracker.TrackerFirstUnknownAndStartedRetriesAreRetained` |
| `tracker_late_admission_cannot_consume_prior_completion` | `tests/router/tx_retry_backpressure_native_completion_tracker_test.cpp:TxRetryBackpressureNativeCompletionTracker.TrackerLateAdmissionCannotConsumePriorCompletion` |
| `tracker_reconnect_invalidates_unconsumed_retirement_but_not_consumed_discard` | `tests/router/tx_retry_backpressure_native_completion_tracker_test.cpp:TxRetryBackpressureNativeCompletionTracker.TrackerReconnectInvalidatesUnconsumedRetirementButNotConsumedDiscard` |
| `tracker_unrelated_side_reset_does_not_invalidate_radio` | `tests/router/tx_retry_backpressure_native_completion_tracker_test.cpp:TxRetryBackpressureNativeCompletionTracker.TrackerUnrelatedSideResetDoesNotInvalidateRadio` |
| `tracker_waits_for_all_frozen_owners_and_rejects_unknown_receipts` | `tests/router/tx_retry_backpressure_native_completion_tracker_test.cpp:TxRetryBackpressureNativeCompletionTracker.TrackerWaitsForAllFrozenOwnersAndRejectsUnknownReceipts` |
| `tracker_wrong_owner_publisher_and_legacy_receipts_retain_work` | `tests/router/tx_retry_backpressure_native_completion_tracker_test.cpp:TxRetryBackpressureNativeCompletionTracker.TrackerWrongOwnerPublisherAndLegacyReceiptsRetainWork` |
| `tracker_timeout_and_side_reuse_never_authorize_old_proofs` | `tests/router/tx_retry_backpressure_native_completion_tracker_test.cpp:TxRetryBackpressureNativeCompletionTracker.TrackerTimeoutAndSideReuseNeverAuthorizeOldProofs` |
| `tracker_retry_provenance_survives_child_queue_admission_and_refusal` | `tests/router/tx_retry_backpressure_native_completion_tracker_test.cpp:TxRetryBackpressureNativeCompletionTracker.TrackerRetryProvenanceSurvivesChildQueueAdmissionAndRefusal` |
| `retry_clock_starts_when_the_write_drains_not_at_handoff` | `tests/router/tx_retry_backpressure_native_completion_tracker_test.cpp:TxRetryBackpressureNativeCompletionTracker.RetryClockStartsWhenTheWriteDrainsNotAtHandoff` |
| `urgent_sends_keep_the_handoff_retry_clock_while_held` | `tests/router/tx_retry_backpressure_native_completion_tracker_test.cpp:TxRetryBackpressureNativeCompletionTracker.UrgentSendsKeepTheHandoffRetryClockWhileHeld` |
| `application_can_complete_a_pending_send_but_never_an_urgent_one` | `tests/router/tx_retry_backpressure_native_completion_tracker_test.cpp:TxRetryBackpressureNativeCompletionTracker.ApplicationCanCompleteAPendingSendButNeverAnUrgentOne` |

### `src/tests/retry_backpressure_native/owner_retries.rs`

| upstream test | C++ port |
| --- | --- |
| `blocked_side_keeps_one_owner_without_minting_e2e_retry_copies` | `tests/router/tx_retry_backpressure_native_owner_retries_test.cpp:TxRetryBackpressureNativeOwnerRetries.BlockedSideKeepsOneOwnerWithoutMintingE2eRetryCopies` |
| `accepted_after_backpressure_gets_a_real_post_admission_retry_interval` | `tests/router/tx_retry_backpressure_native_owner_retries_test.cpp:TxRetryBackpressureNativeOwnerRetries.AcceptedAfterBackpressureGetsARealPostAdmissionRetryInterval` |
| `lost_first_write_still_retries_and_delivers_with_real_receipt` | `tests/router/tx_retry_backpressure_native_owner_retries_test.cpp:TxRetryBackpressureNativeOwnerRetries.LostFirstWriteStillRetriesAndDeliversWithRealReceipt` |
| `blocked_radio_does_not_suppress_genuine_retry_on_another_destination` | `tests/router/tx_retry_backpressure_native_owner_retries_test.cpp:TxRetryBackpressureNativeOwnerRetries.BlockedRadioDoesNotSuppressGenuineRetryOnAnotherDestination` |
| `reentrant_timeout_during_initial_and_claimed_child_callbacks_cannot_mint_copy` | `tests/router/tx_retry_backpressure_native_owner_retries_test.cpp:TxRetryBackpressureNativeOwnerRetries.ReentrantTimeoutDuringInitialAndClaimedChildCallbacksCannotMintCopy` |
| `child_retry_reuses_existing_slot_at_exact_shared_and_queue_budget` | `tests/router/tx_retry_backpressure_native_owner_retries_test.cpp:TxRetryBackpressureNativeOwnerRetries.ChildRetryReusesExistingSlotAtExactSharedAndQueueBudget` |
| `opaque_child_fault_injection_uses_parent_metadata_without_payload_inspection` | `tests/router/tx_retry_backpressure_native_owner_retries_test.cpp:TxRetryBackpressureNativeOwnerRetries.OpaqueChildFaultInjectionUsesParentMetadataWithoutPayloadInspection` |
| `partial_sdt_history_resumes_once_with_one_parent_owned_slot` | `tests/router/tx_retry_backpressure_native_owner_retries_test.cpp:TxRetryBackpressureNativeOwnerRetries.PartialSdtHistoryResumesOnceWithOneParentOwnedSlot` |
| `lost_first_owner_ack_replays_receipt_without_reapplying_control` | `tests/router/tx_retry_backpressure_native_owner_retries_test.cpp:TxRetryBackpressureNativeOwnerRetries.LostFirstOwnerAckReplaysReceiptWithoutReapplyingControl` |
| `compressed_downgrade_refusal_keeps_parent_and_publishes_prepared_owner_before_send` | `tests/router/tx_retry_backpressure_native_owner_retries_test.cpp:TxRetryBackpressureNativeOwnerRetries.CompressedDowngradeRefusalKeepsParentAndPublishesPreparedOwnerBeforeSend` |

### `src/tests/returning_owner.rs`

| upstream test | C++ port |
| --- | --- |
| `a_station_reheard_after_its_route_aged_owns_the_next_frame` | `tests/router/reliable_returning_owner_test.cpp:ReliableReturningOwner.AStationReheardAfterItsRouteAgedOwnsTheNextFrame` |
| `a_returning_peer_that_no_topology_describes_is_asked_for_its_topology` | `tests/router/reliable_returning_owner_test.cpp:ReliableReturningOwner.AReturningPeerThatNoTopologyDescribesIsAskedForItsTopology` |
| `a_departed_owner_still_ages_out` | `tests/router/reliable_returning_owner_test.cpp:ReliableReturningOwner.ADepartedOwnerStillAgesOut` |
| `data_from_an_undescribed_sender_asks_for_topology_and_retries_quickly` | `tests/router/reliable_returning_owner_test.cpp:ReliableReturningOwner.DataFromAnUndescribedSenderAsksForTopologyAndRetriesQuickly` |
| `replay_r2c_rf_status_owners` (`#[ignore]`) | not ported: (#[ignore]d upstream; replays an external radio trace named by environment variables and only prints). |

### `src/tests/route_plan_cache.rs`

| upstream test | C++ port |
| --- | --- |
| `cached_route_plans_follow_expiry_revival_policy_and_topology` | `tests/router/routing_route_plan_cache_test.cpp:RoutingRoutePlanCache.CachedRoutePlansFollowExpiryRevivalPolicyAndTopology` |
| `cached_route_plans_serve_reliable_types_and_follow_sender_renames` | `tests/router/routing_route_plan_cache_test.cpp:RoutingRoutePlanCache.CachedRoutePlansServeReliableTypesAndFollowSenderRenames` |

### `src/tests/router_cold_cycle_trace/admission_and_layout.rs`

| upstream test | C++ port |
| --- | --- |
| `cycle_held_callback_side_reuse_is_aba_safe` | `tests/router/tx_cold_cycle_admission_and_layout_test.cpp:TxColdCycleAdmissionAndLayout.CycleHeldCallbackSideReuseIsAbaSafe` |
| `cycle_admission_token_exhaustion_is_fail_closed` | `tests/router/tx_cold_cycle_admission_and_layout_test.cpp:TxColdCycleAdmissionAndLayout.CycleAdmissionTokenExhaustionIsFailClosed` |
| `cycle_acyclic_failed_endpoint_with_accepted_children_has_no_local_receipt` | `tests/router/tx_cold_cycle_admission_and_layout_test.cpp:TxColdCycleAdmissionAndLayout.CycleAcyclicFailedEndpointWithAcceptedChildrenHasNoLocalReceipt` |
| `cycle_four_independent_backedges_do_not_serialize_deadline` | `tests/router/tx_cold_cycle_admission_and_layout_test.cpp:TxColdCycleAdmissionAndLayout.CycleFourIndependentBackedgesDoNotSerializeDeadline` |
| `cycle_route_layout_reports_real_host_growth` | not ported: it measures Rust type layout: core::mem::size_of of `ReliableReturnRouteState` (which rustc reorders and packs) against a literal Rust baseline struct. C++ keeps upstream's field order without reordering, so a sizeof comparison would measure a different layout, not the upstream property. |
| `cycle_after_drain_duplicates_have_one_receipt_per_input_and_no_data_replay` | `tests/router/tx_cold_cycle_admission_and_layout_test.cpp:TxColdCycleAdmissionAndLayout.CycleAfterDrainDuplicatesHaveOneReceiptPerInputAndNoDataReplay` |
| `cycle_compact_positive_parked_owner_and_receipt_scans_stay_unpinned` | `tests/router/tx_cold_cycle_admission_and_layout_test.cpp:TxColdCycleAdmissionAndLayout.CycleCompactPositiveParkedOwnerAndReceiptScansStayUnpinned` |

### `src/tests/router_cold_cycle_trace/held_callbacks.rs`

| upstream test | C++ port |
| --- | --- |
| `cycle_held_endpoint_remove_readd_cannot_ack_after_cancellation` | `tests/router/tx_cold_cycle_held_callbacks_test.cpp:TxColdCycleHeldCallbacks.CycleHeldEndpointRemoveReaddCannotAckAfterCancellation` |
| `cycle_held_endpoint_ingress_disable_cannot_ack_after_cancellation` | `tests/router/tx_cold_cycle_held_callbacks_test.cpp:TxColdCycleHeldCallbacks.CycleHeldEndpointIngressDisableCannotAckAfterCancellation` |
| `cycle_unreliable_packed_fast_path_never_checks_admission_or_creates_tokens` | `tests/router/tx_cold_cycle_held_callbacks_test.cpp:TxColdCycleHeldCallbacks.CycleUnreliablePackedFastPathNeverChecksAdmissionOrCreatesTokens` |
| `cycle_commit_reservation_releases_after_success` | `tests/router/tx_cold_cycle_held_callbacks_test.cpp:TxColdCycleHeldCallbacks.CycleCommitReservationReleasesAfterSuccess` |
| `cycle_commit_reservation_releases_after_transport_refusal` | `tests/router/tx_cold_cycle_held_callbacks_test.cpp:TxColdCycleHeldCallbacks.CycleCommitReservationReleasesAfterTransportRefusal` |
| `cycle_commit_reservation_releases_after_unwind` | `tests/router/tx_cold_cycle_held_callbacks_test.cpp:TxColdCycleHeldCallbacks.CycleCommitReservationReleasesAfterUnwind` |
| `cycle_commit_reservation_releases_after_ack_budget_refusal` | `tests/router/tx_cold_cycle_held_callbacks_test.cpp:TxColdCycleHeldCallbacks.CycleCommitReservationReleasesAfterAckBudgetRefusal` |

### `src/tests/router_cold_cycle_trace/observer_policy.rs`

| upstream test | C++ port |
| --- | --- |
| `observer_pre_disabled_packet_accepts_once_without_receipt` | `tests/router/tx_cold_cycle_observer_policy_test.cpp:TxColdCycleObserverPolicy.ObserverPreDisabledPacketAcceptsOnceWithoutReceipt` |
| `observer_pre_disabled_packed_accepts_once_without_receipt` | `tests/router/tx_cold_cycle_observer_policy_test.cpp:TxColdCycleObserverPolicy.ObserverPreDisabledPackedAcceptsOnceWithoutReceipt` |
| `observer_pre_disabled_frozen_publisher_keeps_owed_owner` | `tests/router/tx_cold_cycle_observer_policy_test.cpp:TxColdCycleObserverPolicy.ObserverPreDisabledFrozenPublisherKeepsOwedOwner` |
| `observer_repeated_false_during_callback_is_not_cancellation` | `tests/router/tx_cold_cycle_observer_policy_test.cpp:TxColdCycleObserverPolicy.ObserverRepeatedFalseDuringCallbackIsNotCancellation` |
| `observer_true_to_false_still_cancels_and_never_acks_after_drain` | `tests/router/tx_cold_cycle_observer_policy_test.cpp:TxColdCycleObserverPolicy.ObserverTrueToFalseStillCancelsAndNeverAcksAfterDrain` |
| `observer_false_to_true_during_callback_can_emit_legitimate_receipt` | `tests/router/tx_cold_cycle_observer_policy_test.cpp:TxColdCycleObserverPolicy.ObserverFalseToTrueDuringCallbackCanEmitLegitimateReceipt` |
| `observer_repeated_false_is_not_busy_for_unchanged_commit_policy` | `tests/router/tx_cold_cycle_observer_policy_test.cpp:TxColdCycleObserverPolicy.ObserverRepeatedFalseIsNotBusyForUnchangedCommitPolicy` |
| `observer_egress_badarg_invalid_side_preserves_public_error` | `tests/router/tx_cold_cycle_observer_policy_test.cpp:TxColdCycleObserverPolicy.ObserverEgressBadargInvalidSidePreservesPublicError` |
| `observer_egress_badarg_removed_side_preserves_public_error` | `tests/router/tx_cold_cycle_observer_policy_test.cpp:TxColdCycleObserverPolicy.ObserverEgressBadargRemovedSidePreservesPublicError` |

### `src/tests/router_cold_cycle_trace/publishers_and_budgets.rs`

| upstream test | C++ port |
| --- | --- |
| `cycle_edge_receipt_requires_exact_target_source_and_crc_binding` | `tests/router/tx_cold_cycle_publishers_and_budgets_test.cpp:TxColdCyclePublishersAndBudgets.CycleEdgeReceiptRequiresExactTargetSourceAndCrcBinding` |
| `cycle_original_publisher_is_not_a_downstream_obligation` | `tests/router/tx_cold_cycle_publishers_and_budgets_test.cpp:TxColdCyclePublishersAndBudgets.CycleOriginalPublisherIsNotADownstreamObligation` |
| `cycle_assigned_compact_known_publisher_closes_without_self_replay` | `tests/router/tx_cold_cycle_publishers_and_budgets_test.cpp:TxColdCyclePublishersAndBudgets.CycleAssignedCompactKnownPublisherClosesWithoutSelfReplay` |
| `cycle_publisher_filter_preserves_frozen_unknown_and_collision_owners` | `tests/router/tx_cold_cycle_publishers_and_budgets_test.cpp:TxColdCyclePublishersAndBudgets.CyclePublisherFilterPreservesFrozenUnknownAndCollisionOwners` |
| `cycle_incremental_route_budget_refusal_leaks_no_admission_or_receipt` | `tests/router/tx_cold_cycle_publishers_and_budgets_test.cpp:TxColdCyclePublishersAndBudgets.CycleIncrementalRouteBudgetRefusalLeaksNoAdmissionOrReceipt` |
| `cycle_full_return_route_window_reuses_charge_without_growth` | `tests/router/tx_cold_cycle_publishers_and_budgets_test.cpp:TxColdCyclePublishersAndBudgets.CycleFullReturnRouteWindowReusesChargeWithoutGrowth` |

### `src/tests/router_cold_cycle_trace/receipts_and_backedges.rs`

| upstream test | C++ port |
| --- | --- |
| `cold_cycle_owned_dependency_trace` | `tests/router/tx_cold_cycle_receipts_and_backedges_test.cpp:TxColdCycleReceiptsAndBackedges.ColdCycleOwnedDependencyTrace` |
| `cycle_missing_leaf_is_owed_by_its_segment_proxy_not_the_root` | `tests/router/tx_cold_cycle_receipts_and_backedges_test.cpp:TxColdCycleReceiptsAndBackedges.CycleMissingLeafIsOwedByItsSegmentProxyNotTheRoot` |
| `cycle_callback_rejection_cannot_close_backedge` | `tests/router/tx_cold_cycle_receipts_and_backedges_test.cpp:TxColdCycleReceiptsAndBackedges.CycleCallbackRejectionCannotCloseBackedge` |
| `cycle_edge_receipt_refusal_duplicates_and_parent_are_bounded` | `tests/router/tx_cold_cycle_receipts_and_backedges_test.cpp:TxColdCycleReceiptsAndBackedges.CycleEdgeReceiptRefusalDuplicatesAndParentAreBounded` |
| `cycle_reversed_arrival_order_still_completes_within_500ms` | `tests/router/tx_cold_cycle_receipts_and_backedges_test.cpp:TxColdCycleReceiptsAndBackedges.CycleReversedArrivalOrderStillCompletesWithin500ms` |
| `cycle_normal_endpoint_rejection_never_acknowledges` | `tests/router/tx_cold_cycle_receipts_and_backedges_test.cpp:TxColdCycleReceiptsAndBackedges.CycleNormalEndpointRejectionNeverAcknowledges` |
| `cycle_disabled_nonparent_egress_does_not_consume_receipt` | `tests/router/tx_cold_cycle_receipts_and_backedges_test.cpp:TxColdCycleReceiptsAndBackedges.CycleDisabledNonparentEgressDoesNotConsumeReceipt` |
| `cycle_concurrent_uncommitted_nv_callback_is_not_acceptance` | `tests/router/tx_cold_cycle_receipts_and_backedges_test.cpp:TxColdCycleReceiptsAndBackedges.CycleConcurrentUncommittedNvCallbackIsNotAcceptance` |
| `cycle_multiple_backedges_keep_all_owner_deadline` | `tests/router/tx_cold_cycle_receipts_and_backedges_test.cpp:TxColdCycleReceiptsAndBackedges.CycleMultipleBackedgesKeepAllOwnerDeadline` |

### `src/tests/router_managed_refresh/lifecycle_and_eviction.rs`

| upstream test | C++ port |
| --- | --- |
| `generic_managed_subscription_reserve_refusal_is_transactional` | `tests/router/routing_managed_refresh_lifecycle_and_eviction_test.cpp:RoutingManagedRefreshLifecycleAndEviction.GenericManagedSubscriptionReserveRefusalIsTransactional` |
| `generic_managed_refresh_cycle_is_bounded_and_keeps_warm_observers` | `tests/router/routing_managed_refresh_lifecycle_and_eviction_test.cpp:RoutingManagedRefreshLifecycleAndEviction.GenericManagedRefreshCycleIsBoundedAndKeepsWarmObservers` |
| `generic_managed_refresh_side_lifecycle_cancels_old_grant` | `tests/router/routing_managed_refresh_lifecycle_and_eviction_test.cpp:RoutingManagedRefreshLifecycleAndEviction.GenericManagedRefreshSideLifecycleCancelsOldGrant` |
| `generic_managed_warm_get_renews_without_row_allocation` | `tests/router/routing_managed_refresh_lifecycle_and_eviction_test.cpp:RoutingManagedRefreshLifecycleAndEviction.GenericManagedWarmGetRenewsWithoutRowAllocation` |
| `generic_managed_refresh_consumed_get_survives_recent_id_eviction` | `tests/router/routing_managed_refresh_lifecycle_and_eviction_test.cpp:RoutingManagedRefreshLifecycleAndEviction.GenericManagedRefreshConsumedGetSurvivesRecentIdEviction` |
| `generic_managed_refresh_stable_value_survives_return_route_eviction` | `tests/router/routing_managed_refresh_lifecycle_and_eviction_test.cpp:RoutingManagedRefreshLifecycleAndEviction.GenericManagedRefreshStableValueSurvivesReturnRouteEviction` |
| `generic_managed_refresh_alternating_old_gets_have_independent_cooldown` | `tests/router/routing_managed_refresh_lifecycle_and_eviction_test.cpp:RoutingManagedRefreshLifecycleAndEviction.GenericManagedRefreshAlternatingOldGetsHaveIndependentCooldown` |

### `src/tests/router_managed_refresh/priority_and_layout.rs`

| upstream test | C++ port |
| --- | --- |
| `generic_managed_refresh_large_low_priority_keeps_writer_policy_and_control_progress` | `tests/router/routing_managed_refresh_priority_and_layout_test.cpp:RoutingManagedRefreshPriorityAndLayout.GenericManagedRefreshLargeLowPriorityKeepsWriterPolicyAndControlProgress` |
| `generic_managed_refresh_actual_native_layout_and_queue_charge` | `tests/router/routing_managed_refresh_priority_and_layout_test.cpp:RoutingManagedRefreshPriorityAndLayout.GenericManagedRefreshActualNativeLayoutAndQueueCharge` |
| `generic_managed_refresh_compact_arena_has_no_repeated_pin_or_handle_growth` | `tests/router/routing_managed_refresh_priority_and_layout_test.cpp:RoutingManagedRefreshPriorityAndLayout.GenericManagedRefreshCompactArenaHasNoRepeatedPinOrHandleGrowth` |
| `generic_managed_refresh_known_queued_hop_must_not_claim_abort` | `tests/router/routing_managed_refresh_priority_and_layout_test.cpp:RoutingManagedRefreshPriorityAndLayout.GenericManagedRefreshKnownQueuedHopMustNotClaimAbort` |

### `src/tests/router_managed_refresh/refresh_paths.rs`

| upstream test | C++ port |
| --- | --- |
| `generic_managed_refresh_direct` | `tests/router/routing_managed_refresh_paths_test.cpp:RoutingManagedRefreshPaths.GenericManagedRefreshDirect` |
| `generic_managed_refresh_proxy` | `tests/router/routing_managed_refresh_paths_test.cpp:RoutingManagedRefreshPaths.GenericManagedRefreshProxy` |
| `generic_managed_refresh_branch` | `tests/router/routing_managed_refresh_paths_test.cpp:RoutingManagedRefreshPaths.GenericManagedRefreshBranch` |
| `generic_managed_refresh_multihop` | `tests/router/routing_managed_refresh_paths_test.cpp:RoutingManagedRefreshPaths.GenericManagedRefreshMultihop` |
| `generic_managed_rejected_callback_invalidation_retries` | `tests/router/routing_managed_refresh_paths_test.cpp:RoutingManagedRefreshPaths.GenericManagedRejectedCallbackInvalidationRetries` |
| `generic_managed_fresh_revision_crosses_completed_proxy` | `tests/router/routing_managed_refresh_paths_test.cpp:RoutingManagedRefreshPaths.GenericManagedFreshRevisionCrossesCompletedProxy` |
| `generic_managed_refresh_hop_survives_old_ack_and_transport_refusal` | `tests/router/routing_managed_refresh_paths_test.cpp:RoutingManagedRefreshPaths.GenericManagedRefreshHopSurvivesOldAckAndTransportRefusal` |
| `generic_managed_refresh_no_get_does_not_bypass_completed_duplicate` | `tests/router/routing_managed_refresh_paths_test.cpp:RoutingManagedRefreshPaths.GenericManagedRefreshNoGetDoesNotBypassCompletedDuplicate` |
| `generic_managed_refresh_duplicate_request_and_observation_are_bounded` | `tests/router/routing_managed_refresh_paths_test.cpp:RoutingManagedRefreshPaths.GenericManagedRefreshDuplicateRequestAndObservationAreBounded` |
| `generic_managed_refresh_grant_cancels_on_different_revision` | `tests/router/routing_managed_refresh_paths_test.cpp:RoutingManagedRefreshPaths.GenericManagedRefreshGrantCancelsOnDifferentRevision` |
| `generic_managed_refresh_shared_admission_refusal_keeps_grant` | `tests/router/routing_managed_refresh_paths_test.cpp:RoutingManagedRefreshPaths.GenericManagedRefreshSharedAdmissionRefusalKeepsGrant` |
| `generic_managed_refresh_wrong_ingress_does_not_consume_grant` | `tests/router/routing_managed_refresh_paths_test.cpp:RoutingManagedRefreshPaths.GenericManagedRefreshWrongIngressDoesNotConsumeGrant` |
| `generic_managed_refresh_lease_and_clock_backstep_cannot_rearm` | `tests/router/routing_managed_refresh_paths_test.cpp:RoutingManagedRefreshPaths.GenericManagedRefreshLeaseAndClockBackstepCannotRearm` |
| `generic_managed_refresh_same_source_identity_does_not_reapply_warm_observers` | `tests/router/routing_managed_refresh_paths_test.cpp:RoutingManagedRefreshPaths.GenericManagedRefreshSameSourceIdentityDoesNotReapplyWarmObservers` |

### `src/tests/router_tests/discovery_tests/e2e_crypto.rs`

| upstream test | C++ port |
| --- | --- |
| `required_e2e_type_rejects_tx_without_crypto_support` | `tests/router/routing_discovery_e2e_crypto_test.cpp:RoutingDiscoveryE2eCrypto.RequiredE2eTypeRejectsTxWithoutCryptoSupport` |
| `forced_e2e_router_rejects_plain_user_data_without_crypto_support` | `tests/router/routing_discovery_e2e_crypto_test.cpp:RoutingDiscoveryE2eCrypto.ForcedE2eRouterRejectsPlainUserDataWithoutCryptoSupport` |
| `preferred_e2e_type_seals_packed_side_payload_and_roundtrips` | `tests/router/routing_discovery_e2e_crypto_test.cpp:RoutingDiscoveryE2eCrypto.PreferredE2eTypeSealsPackedSidePayloadAndRoundtrips` |
| `software_crypto_fallback_seals_payload_when_no_shim_is_registered` | `tests/router/routing_discovery_e2e_crypto_test.cpp:RoutingDiscoveryE2eCrypto.SoftwareCryptoFallbackSealsPayloadWhenNoShimIsRegistered` |
| `encrypted_payload_rejects_authenticated_header_tamper` | `tests/router/routing_discovery_e2e_crypto_test.cpp:RoutingDiscoveryE2eCrypto.EncryptedPayloadRejectsAuthenticatedHeaderTamper` |
| `preferred_e2e_fanout_reaches_three_boards_with_same_endpoint_and_rejects_mods` | `tests/router/routing_discovery_e2e_crypto_test.cpp:RoutingDiscoveryE2eCrypto.PreferredE2eFanoutReachesThreeBoardsWithSameEndpointAndRejectsMods` |
| `relay_and_handlerless_router_forward_sealed_frames_without_the_key` | `tests/router/routing_discovery_e2e_crypto_test.cpp:RoutingDiscoveryE2eCrypto.RelayAndHandlerlessRouterForwardSealedFramesWithoutTheKey` |

### `src/tests/router_tests/discovery_tests/election_and_recovery.rs`

| upstream test | C++ port |
| --- | --- |
| `discovery_master_election_prefers_central_low_hop_router` | `tests/router/routing_discovery_election_test.cpp:RoutingDiscoveryElection.DiscoveryMasterElectionPrefersCentralLowHopRouter` |
| `preferred_discovery_master_restart_request_gets_adjacent_snapshot` | `tests/router/routing_discovery_election_test.cpp:RoutingDiscoveryElection.PreferredDiscoveryMasterRestartRequestGetsAdjacentSnapshot` |
| `missing_preferred_discovery_master_falls_back_to_normal_election` | `tests/router/routing_discovery_election_test.cpp:RoutingDiscoveryElection.MissingPreferredDiscoveryMasterFallsBackToNormalElection` |
| `topology_recovery_request_is_answered_on_ingress_without_master_identity` | `tests/router/routing_discovery_election_test.cpp:RoutingDiscoveryElection.TopologyRecoveryRequestIsAnsweredOnIngressWithoutMasterIdentity` |
| `compact_sender_resolves_from_bridge_connection_only_topology` | `tests/router/routing_discovery_election_test.cpp:RoutingDiscoveryElection.CompactSenderResolvesFromBridgeConnectionOnlyTopology` |
| `missing_topology_baseline_retries_bounded_recovery_until_full_snapshot_arrives` | `tests/router/routing_discovery_election_test.cpp:RoutingDiscoveryElection.MissingTopologyBaselineRetriesBoundedRecoveryUntilFullSnapshotArrives` |
| `relay_answers_recovery_request_with_full_ingress_snapshot` | `tests/router/routing_discovery_election_test.cpp:RoutingDiscoveryElection.RelayAnswersRecoveryRequestWithFullIngressSnapshot` |
| `relay_discovery_keeps_downstream_nodes_behind_the_bridge` | `tests/router/routing_discovery_election_test.cpp:RoutingDiscoveryElection.RelayDiscoveryKeepsDownstreamNodesBehindTheBridge` |
| `discovery_master_election_uses_deterministic_tiebreaks_and_fails_over` | `tests/router/routing_discovery_election_test.cpp:RoutingDiscoveryElection.DiscoveryMasterElectionUsesDeterministicTiebreaksAndFailsOver` |
| `unknown_remote_endpoint_does_not_flood_without_discovery_route` | `tests/router/routing_discovery_election_test.cpp:RoutingDiscoveryElection.UnknownRemoteEndpointDoesNotFloodWithoutDiscoveryRoute` |
| `unknown_remote_endpoint_does_not_fallback_to_single_side_after_topology_exists` | `tests/router/routing_discovery_election_test.cpp:RoutingDiscoveryElection.UnknownRemoteEndpointDoesNotFallbackToSingleSideAfterTopologyExists` |

### `src/tests/router_tests/discovery_tests/failover_and_periodic.rs`

| upstream test | C++ port |
| --- | --- |
| `router_failover_route_mode_switches_when_preferred_path_expires` | `tests/router/routing_discovery_failover_test.cpp:RoutingDiscoveryFailover.RouterFailoverRouteModeSwitchesWhenPreferredPathExpires` |
| `router_weighted_route_mode_falls_back_to_remaining_path_when_other_path_expires` | `tests/router/routing_discovery_failover_test.cpp:RoutingDiscoveryFailover.RouterWeightedRouteModeFallsBackToRemainingPathWhenOtherPathExpires` |
| `router_failover_route_mode_switches_when_preferred_side_is_removed` | `tests/router/routing_discovery_failover_test.cpp:RoutingDiscoveryFailover.RouterFailoverRouteModeSwitchesWhenPreferredSideIsRemoved` |
| `relay_weighted_route_mode_splits_discovered_paths_by_weight` | `tests/router/routing_discovery_failover_test.cpp:RoutingDiscoveryFailover.RelayWeightedRouteModeSplitsDiscoveredPathsByWeight` |
| `relay_failover_route_mode_switches_when_preferred_path_expires` | `tests/router/routing_discovery_failover_test.cpp:RoutingDiscoveryFailover.RelayFailoverRouteModeSwitchesWhenPreferredPathExpires` |
| `relay_weighted_route_mode_falls_back_to_remaining_path_when_other_path_expires` | `tests/router/routing_discovery_failover_test.cpp:RoutingDiscoveryFailover.RelayWeightedRouteModeFallsBackToRemainingPathWhenOtherPathExpires` |
| `relay_failover_route_mode_switches_when_preferred_side_is_removed` | `tests/router/routing_discovery_failover_test.cpp:RoutingDiscoveryFailover.RelayFailoverRouteModeSwitchesWhenPreferredSideIsRemoved` |
| `router_can_disable_ingress_for_a_side` | `tests/router/routing_discovery_failover_test.cpp:RoutingDiscoveryFailover.RouterCanDisableIngressForASide` |
| `router_periodic_dispatches_discovery_and_timesync_when_enabled` | `tests/router/routing_discovery_failover_test.cpp:RoutingDiscoveryFailover.RouterPeriodicDispatchesDiscoveryAndTimesyncWhenEnabled` |
| `router_periodic_can_skip_timesync_but_still_dispatch_discovery` | `tests/router/routing_discovery_failover_test.cpp:RoutingDiscoveryFailover.RouterPeriodicCanSkipTimesyncButStillDispatchDiscovery` |
| `queued_timesync_packets_precede_normal_telemetry` | `tests/router/routing_discovery_failover_test.cpp:RoutingDiscoveryFailover.QueuedTimesyncPacketsPrecedeNormalTelemetry` |
| `queued_discovery_packets_precede_normal_telemetry` | `tests/router/routing_discovery_failover_test.cpp:RoutingDiscoveryFailover.QueuedDiscoveryPacketsPrecedeNormalTelemetry` |
| `reliable_packets_use_discovery_selection_instead_of_flooding` | `tests/router/routing_discovery_failover_test.cpp:RoutingDiscoveryFailover.ReliablePacketsUseDiscoverySelectionInsteadOfFlooding` |

### `src/tests/router_tests/discovery_tests/identity_and_capabilities.rs`

| upstream test | C++ port |
| --- | --- |
| `compact_discovery_sender_reuses_hostname_learned_from_address_packet` | `tests/router/routing_discovery_identity_test.cpp:RoutingDiscoveryIdentity.CompactDiscoverySenderReusesHostnameLearnedFromAddressPacket` |
| `compact_topology_identifies_sender_by_embedded_board_name` | `tests/router/routing_discovery_identity_test.cpp:RoutingDiscoveryIdentity.CompactTopologyIdentifiesSenderByEmbeddedBoardName` |
| `discovery_link_capabilities_roundtrip` | `tests/router/routing_discovery_identity_test.cpp:RoutingDiscoveryIdentity.DiscoveryLinkCapabilitiesRoundtrip` |
| `router_discovery_advertises_side_link_capabilities` | `tests/router/routing_discovery_identity_test.cpp:RoutingDiscoveryIdentity.RouterDiscoveryAdvertisesSideLinkCapabilities` |

### `src/tests/router_tests/discovery_tests/link_local_and_timesync.rs`

| upstream test | C++ port |
| --- | --- |
| `relay_exports_aggregated_topology` | `tests/router/routing_discovery_link_local_test.cpp:RoutingDiscoveryLinkLocal.RelayExportsAggregatedTopology` |
| `relay_periodic_dispatches_discovery` | `tests/router/routing_discovery_link_local_test.cpp:RoutingDiscoveryLinkLocal.RelayPeriodicDispatchesDiscovery` |
| `relay_end_to_end_acked_holders_clear_when_discovered_holder_expires` | `tests/router/routing_discovery_link_local_test.cpp:RoutingDiscoveryLinkLocal.RelayEndToEndAckedHoldersClearWhenDiscoveredHolderExpires` |
| `relay_keeps_forwarding_to_unacked_destinations_after_reachability_changes` | `tests/router/routing_discovery_link_local_test.cpp:RoutingDiscoveryLinkLocal.RelayKeepsForwardingToUnackedDestinationsAfterReachabilityChanges` |
| `reliable_relay_state_stays_bounded_under_unacked_traffic` | `tests/router/routing_discovery_link_local_test.cpp:RoutingDiscoveryLinkLocal.ReliableRelayStateStaysBoundedUnderUnackedTraffic` |
| `link_local_only_packets_stay_on_software_bus_sides` | `tests/router/routing_discovery_link_local_test.cpp:RoutingDiscoveryLinkLocal.LinkLocalOnlyPacketsStayOnSoftwareBusSides` |
| `runtime_registered_ipc_stays_off_network_sides` | `tests/router/routing_discovery_link_local_test.cpp:RoutingDiscoveryLinkLocal.RuntimeRegisteredIpcStaysOffNetworkSides` |
| `link_local_routes_ignore_non_link_local_discovery_candidates` | `tests/router/routing_discovery_link_local_test.cpp:RoutingDiscoveryLinkLocal.LinkLocalRoutesIgnoreNonLinkLocalDiscoveryCandidates` |
| `relay_link_local_routes_ignore_non_link_local_discovery_candidates` | `tests/router/routing_discovery_link_local_test.cpp:RoutingDiscoveryLinkLocal.RelayLinkLocalRoutesIgnoreNonLinkLocalDiscoveryCandidates` |
| `discovery_hides_link_local_endpoints_from_network_sides` | `tests/router/routing_discovery_link_local_test.cpp:RoutingDiscoveryLinkLocal.DiscoveryHidesLinkLocalEndpointsFromNetworkSides` |
| `discovery_keeps_timesync_endpoint_out_of_user_reachability_when_enabled` | `tests/router/routing_discovery_link_local_test.cpp:RoutingDiscoveryLinkLocal.DiscoveryKeepsTimesyncEndpointOutOfUserReachabilityWhenEnabled` |
| `timesync_packets_use_discovery_candidates_instead_of_flooding` | `tests/router/routing_discovery_link_local_test.cpp:RoutingDiscoveryLinkLocal.TimesyncPacketsUseDiscoveryCandidatesInsteadOfFlooding` |
| `timesync_announcements_propagate_away_from_the_source` | `tests/router/routing_discovery_link_local_test.cpp:RoutingDiscoveryLinkLocal.TimesyncAnnouncementsPropagateAwayFromTheSource` |
| `discovery_advertises_local_timesync_source_ids` | `tests/router/routing_discovery_link_local_test.cpp:RoutingDiscoveryLinkLocal.DiscoveryAdvertisesLocalTimesyncSourceIds` |
| `timesync_requests_prefer_exact_discovered_source_route` | `tests/router/routing_discovery_link_local_test.cpp:RoutingDiscoveryLinkLocal.TimesyncRequestsPreferExactDiscoveredSourceRoute` |
| `timesync_responses_return_only_to_requesting_side` | `tests/router/routing_discovery_link_local_test.cpp:RoutingDiscoveryLinkLocal.TimesyncResponsesReturnOnlyToRequestingSide` |

### `src/tests/router_tests/discovery_tests/network_variables.rs`

| upstream test | C++ port |
| --- | --- |
| `managed_variable_request_replays_latest_value_to_endpoint_handler` | `tests/router/routing_discovery_network_variables_test.cpp:RoutingDiscoveryNetworkVariables.ManagedVariableRequestReplaysLatestValueToEndpointHandler` |
| `read_only_variable_replica_relays_refresh_request` | `tests/router/routing_discovery_network_variables_test.cpp:RoutingDiscoveryNetworkVariables.ReadOnlyVariableReplicaRelaysRefreshRequest` |
| `network_variable_getter_requests_missing_value_and_uses_cache` | `tests/router/routing_discovery_network_variables_test.cpp:RoutingDiscoveryNetworkVariables.NetworkVariableGetterRequestsMissingValueAndUsesCache` |
| `network_variable_update_callback_runs_on_inbound_cache_change` | `tests/router/routing_discovery_network_variables_test.cpp:RoutingDiscoveryNetworkVariables.NetworkVariableUpdateCallbackRunsOnInboundCacheChange` |
| `network_variable_rejects_an_out_of_order_older_update` | `tests/router/routing_discovery_network_variables_test.cpp:RoutingDiscoveryNetworkVariables.NetworkVariableRejectsAnOutOfOrderOlderUpdate` |
| `network_variable_accepts_rapid_same_timestamp_updates` | `tests/router/routing_discovery_network_variables_test.cpp:RoutingDiscoveryNetworkVariables.NetworkVariableAcceptsRapidSameTimestampUpdates` |
| `compact_sender_alias_cannot_roll_back_a_newer_managed_value` | `tests/router/routing_discovery_network_variables_test.cpp:RoutingDiscoveryNetworkVariables.CompactSenderAliasCannotRollBackANewerManagedValue` |
| `network_variable_setter_caches_and_respects_permissions` | `tests/router/routing_discovery_network_variables_test.cpp:RoutingDiscoveryNetworkVariables.NetworkVariableSetterCachesAndRespectsPermissions` |
| `reentrant_network_variable_update_precedes_ordinary_user_queue` | `tests/router/routing_discovery_network_variables_test.cpp:RoutingDiscoveryNetworkVariables.ReentrantNetworkVariableUpdatePrecedesOrdinaryUserQueue` |
| `compact_transport_callback_preserves_network_variable_priority` | `tests/router/routing_discovery_network_variables_test.cpp:RoutingDiscoveryNetworkVariables.CompactTransportCallbackPreservesNetworkVariablePriority` |
| `router_and_relay_memory_layout_exports_queue_breakdown` | `tests/router/routing_discovery_network_variables_test.cpp:RoutingDiscoveryNetworkVariables.RouterAndRelayMemoryLayoutExportsQueueBreakdown` |
| `router_runtime_memory_budget_caps_queued_state` | `tests/router/routing_discovery_network_variables_test.cpp:RoutingDiscoveryNetworkVariables.RouterRuntimeMemoryBudgetCapsQueuedState` |
| `relay_runtime_memory_budget_caps_queued_state` | `tests/router/routing_discovery_network_variables_test.cpp:RoutingDiscoveryNetworkVariables.RelayRuntimeMemoryBudgetCapsQueuedState` |

### `src/tests/router_tests/discovery_tests/ownership.rs`

| upstream test | C++ port |
| --- | --- |
| `discovered_endpoint_routes_reliably_back_across_a_two_sided_gateway` | `tests/router/routing_discovery_ownership_test.cpp:RoutingDiscoveryOwnership.DiscoveredEndpointRoutesReliablyBackAcrossATwoSidedGateway` |
| `managed_variable_reaches_every_owner_behind_a_two_sided_router` | `tests/router/routing_discovery_ownership_test.cpp:RoutingDiscoveryOwnership.ManagedVariableReachesEveryOwnerBehindATwoSidedRouter` |
| `address_summary_does_not_replace_detailed_endpoint_ownership` | `tests/router/routing_discovery_ownership_test.cpp:RoutingDiscoveryOwnership.AddressSummaryDoesNotReplaceDetailedEndpointOwnership` |
| `minimal_discovery_ping_preserves_ownership_until_explicit_withdrawal` | `tests/router/routing_discovery_ownership_test.cpp:RoutingDiscoveryOwnership.MinimalDiscoveryPingPreservesOwnershipUntilExplicitWithdrawal` |
| `topology_requests_use_elected_master_and_late_joiners_get_fresh_topology` | `tests/router/routing_discovery_ownership_test.cpp:RoutingDiscoveryOwnership.TopologyRequestsUseElectedMasterAndLateJoinersGetFreshTopology` |
| `timesync_leadership_is_separate_from_discovery_master_election` | `tests/router/routing_discovery_ownership_test.cpp:RoutingDiscoveryOwnership.TimesyncLeadershipIsSeparateFromDiscoveryMasterElection` |

### `src/tests/router_tests/discovery_tests/queue_service.rs`

| upstream test | C++ port |
| --- | --- |
| `immediate_cross_wired_router_reentry_falls_back_to_queue` | `tests/router/routing_discovery_queue_service_test.cpp:RoutingDiscoveryQueueService.ImmediateCrossWiredRouterReentryFallsBackToQueue` |
| `missing_schema_recovery_retries_until_valid_merge_without_flooding_other_links` | `tests/router/routing_discovery_queue_service_test.cpp:RoutingDiscoveryQueueService.MissingSchemaRecoveryRetriesUntilValidMergeWithoutFloodingOtherLinks` |
| `ingress_without_matching_route_does_not_spill_to_only_other_link` | `tests/router/routing_discovery_queue_service_test.cpp:RoutingDiscoveryQueueService.IngressWithoutMatchingRouteDoesNotSpillToOnlyOtherLink` |
| `non_owner_relay_translates_downstream_ack_to_original_contract` | `tests/router/routing_discovery_queue_service_test.cpp:RoutingDiscoveryQueueService.NonOwnerRelayTranslatesDownstreamAckToOriginalContract` |
| `explicit_queue_drains_do_not_generate_periodic_discovery` | `tests/router/routing_discovery_queue_service_test.cpp:RoutingDiscoveryQueueService.ExplicitQueueDrainsDoNotGeneratePeriodicDiscovery` |
| `bounded_discovery_drain_yields_before_routing_remaining_announcements` | `tests/router/routing_discovery_queue_service_test.cpp:RoutingDiscoveryQueueService.BoundedDiscoveryDrainYieldsBeforeRoutingRemainingAnnouncements` |
| `queued_schema_request_defers_response_transmission_to_tx_service` | `tests/router/routing_discovery_queue_service_test.cpp:RoutingDiscoveryQueueService.QueuedSchemaRequestDefersResponseTransmissionToTxService` |
| `busy_transport_yields_without_spinning_or_blocking_healthy_side` | `tests/router/routing_discovery_queue_service_test.cpp:RoutingDiscoveryQueueService.BusyTransportYieldsWithoutSpinningOrBlockingHealthySide` |
| `one_best_effort_publication_advances_weighted_route_cursor_once` | `tests/router/routing_discovery_queue_service_test.cpp:RoutingDiscoveryQueueService.OneBestEffortPublicationAdvancesWeightedRouteCursorOnce` |
| `forwarding_one_clock_announcement_consumes_one_slow_link_allowance` | `tests/router/routing_discovery_queue_service_test.cpp:RoutingDiscoveryQueueService.ForwardingOneClockAnnouncementConsumesOneSlowLinkAllowance` |
| `failed_clock_handoff_does_not_spend_its_slow_link_allowance` | `tests/router/routing_discovery_queue_service_test.cpp:RoutingDiscoveryQueueService.FailedClockHandoffDoesNotSpendItsSlowLinkAllowance` |

### `src/tests/router_tests/discovery_tests/relay_routes.rs`

| upstream test | C++ port |
| --- | --- |
| `relay_uses_discovery_routes_for_selective_fanout` | `tests/router/routing_discovery_relay_routes_test.cpp:RoutingDiscoveryRelayRoutes.RelayUsesDiscoveryRoutesForSelectiveFanout` |
| `relay_advertises_only_remote_routes_on_each_side` | `tests/router/routing_discovery_relay_routes_test.cpp:RoutingDiscoveryRelayRoutes.RelayAdvertisesOnlyRemoteRoutesOnEachSide` |
| `relay_runtime_routes_support_asymmetric_and_ingress_only_links` | `tests/router/routing_discovery_relay_routes_test.cpp:RoutingDiscoveryRelayRoutes.RelayRuntimeRoutesSupportAsymmetricAndIngressOnlyLinks` |
| `relay_can_disable_ingress_for_a_side` | `tests/router/routing_discovery_relay_routes_test.cpp:RoutingDiscoveryRelayRoutes.RelayCanDisableIngressForASide` |
| `relay_typed_routes_can_target_one_or_many_sides` | `tests/router/routing_discovery_relay_routes_test.cpp:RoutingDiscoveryRelayRoutes.RelayTypedRoutesCanTargetOneOrManySides` |
| `relay_remove_side_stops_transmit_and_rejects_removed_ingress` | `tests/router/routing_discovery_relay_routes_test.cpp:RoutingDiscoveryRelayRoutes.RelayRemoveSideStopsTransmitAndRejectsRemovedIngress` |
| `relay_remove_side_updates_discovery_routes_and_announces_remaining_topology` | `tests/router/routing_discovery_relay_routes_test.cpp:RoutingDiscoveryRelayRoutes.RelayRemoveSideUpdatesDiscoveryRoutesAndAnnouncesRemainingTopology` |

### `src/tests/router_tests/discovery_tests/relayed_receipts.rs`

| upstream test | C++ port |
| --- | --- |
| `relayed_copy_held_by_a_driver_queue_is_known_satisfied_once_every_owner_acked` | `tests/router/routing_discovery_relayed_receipts_test.cpp:RoutingDiscoveryRelayedReceipts.RelayedCopyHeldByADriverQueueIsKnownSatisfiedOnceEveryOwnerAcked` |
| `relay_replays_cached_receipt_for_a_duplicate_every_owner_already_acked` | `tests/router/routing_discovery_relayed_receipts_test.cpp:RoutingDiscoveryRelayedReceipts.RelayReplaysCachedReceiptForADuplicateEveryOwnerAlreadyAcked` |

### `src/tests/router_tests/discovery_tests/reliable_tracking.rs`

| upstream test | C++ port |
| --- | --- |
| `route_expiry_does_not_acknowledge_either_reliable_mode` | `tests/router/routing_discovery_reliable_tracking_test.cpp:RoutingDiscoveryReliableTracking.RouteExpiryDoesNotAcknowledgeEitherReliableMode` |
| `in_flight_end_to_end_destinations_survive_topology_reachability_changes` | `tests/router/routing_discovery_reliable_tracking_test.cpp:RoutingDiscoveryReliableTracking.InFlightEndToEndDestinationsSurviveTopologyReachabilityChanges` |
| `in_flight_end_to_end_destinations_survive_runtime_data_type_removal` | `tests/router/routing_discovery_reliable_tracking_test.cpp:RoutingDiscoveryReliableTracking.InFlightEndToEndDestinationsSurviveRuntimeDataTypeRemoval` |
| `explicit_target_contract_skips_wrong_local_router_delivery` | `tests/router/routing_discovery_reliable_tracking_test.cpp:RoutingDiscoveryReliableTracking.ExplicitTargetContractSkipsWrongLocalRouterDelivery` |
| `reliable_router_state_stays_bounded_under_unacked_traffic` | `tests/router/routing_discovery_reliable_tracking_test.cpp:RoutingDiscoveryReliableTracking.ReliableRouterStateStaysBoundedUnderUnackedTraffic` |
| `discovery_topology_counts_against_shared_queue_budget` | `tests/router/routing_discovery_reliable_tracking_test.cpp:RoutingDiscoveryReliableTracking.DiscoveryTopologyCountsAgainstSharedQueueBudget` |
| `multi_node_memory_exhaustion_keeps_runtime_pools_bounded` | `tests/router/routing_discovery_reliable_tracking_test.cpp:RoutingDiscoveryReliableTracking.MultiNodeMemoryExhaustionKeepsRuntimePoolsBounded` |
| `queued_packed_discovery_learns_routes_for_locally_handled_endpoints` | `tests/router/routing_discovery_reliable_tracking_test.cpp:RoutingDiscoveryReliableTracking.QueuedPackedDiscoveryLearnsRoutesForLocallyHandledEndpoints` |
| `queued_packet_discovery_updates_route_table_after_full_queue_drain` | `tests/router/routing_discovery_reliable_tracking_test.cpp:RoutingDiscoveryReliableTracking.QueuedPacketDiscoveryUpdatesRouteTableAfterFullQueueDrain` |
| `queued_packed_discovery_timesync_sources_update_route_table_after_full_queue_drain` | `tests/router/routing_discovery_reliable_tracking_test.cpp:RoutingDiscoveryReliableTracking.QueuedPackedDiscoveryTimesyncSourcesUpdateRouteTableAfterFullQueueDrain` |
| `queued_packed_discovery_from_same_sender_is_ignored_and_local_endpoint_does_not_flood` | `tests/router/routing_discovery_reliable_tracking_test.cpp:RoutingDiscoveryReliableTracking.QueuedPackedDiscoveryFromSameSenderIsIgnoredAndLocalEndpointDoesNotFlood` |

### `src/tests/router_tests/discovery_tests/route_selection.rs`

| upstream test | C++ port |
| --- | --- |
| `router_uses_discovery_routes_for_outbound_packets` | `tests/router/routing_discovery_route_selection_test.cpp:RoutingDiscoveryRouteSelection.RouterUsesDiscoveryRoutesForOutboundPackets` |
| `router_prefers_direct_topology_path_over_reflected_route` | `tests/router/routing_discovery_route_selection_test.cpp:RoutingDiscoveryRouteSelection.RouterPrefersDirectTopologyPathOverReflectedRoute` |
| `discovery_uses_split_horizon_for_reachable_endpoints` | `tests/router/routing_discovery_route_selection_test.cpp:RoutingDiscoveryRouteSelection.DiscoveryUsesSplitHorizonForReachableEndpoints` |
| `discovery_advertisements_are_republished_hop_by_hop` | `tests/router/routing_discovery_route_selection_test.cpp:RoutingDiscoveryRouteSelection.DiscoveryAdvertisementsAreRepublishedHopByHop` |
| `discovered_network_variable_owner_avoids_endpoint_fanout` | `tests/router/routing_discovery_route_selection_test.cpp:RoutingDiscoveryRouteSelection.DiscoveredNetworkVariableOwnerAvoidsEndpointFanout` |
| `queued_discovery_is_processed_before_queued_telemetry_routing` | `tests/router/routing_discovery_route_selection_test.cpp:RoutingDiscoveryRouteSelection.QueuedDiscoveryIsProcessedBeforeQueuedTelemetryRouting` |
| `reliable_immediate_tx_prefers_highest_overlap_discovered_holder` | `tests/router/routing_discovery_route_selection_test.cpp:RoutingDiscoveryRouteSelection.ReliableImmediateTxPrefersHighestOverlapDiscoveredHolder` |
| `reliable_queued_tx_prefers_highest_overlap_discovered_holder` | `tests/router/routing_discovery_route_selection_test.cpp:RoutingDiscoveryRouteSelection.ReliableQueuedTxPrefersHighestOverlapDiscoveredHolder` |
| `reliable_tracking_ignores_local_endpoint_only_discovery_announcers` | `tests/router/routing_discovery_route_selection_test.cpp:RoutingDiscoveryRouteSelection.ReliableTrackingIgnoresLocalEndpointOnlyDiscoveryAnnouncers` |
| `reliable_command_re_resolves_at_an_aggregated_discovery_next_hop` | `tests/router/routing_discovery_route_selection_test.cpp:RoutingDiscoveryRouteSelection.ReliableCommandReResolvesAtAnAggregatedDiscoveryNextHop` |

### `src/tests/router_tests/discovery_tests/runtime_routes.rs`

| upstream test | C++ port |
| --- | --- |
| `router_runtime_routes_support_asymmetric_and_ingress_only_links` | `tests/router/routing_discovery_runtime_routes_test.cpp:RoutingDiscoveryRuntimeRoutes.RouterRuntimeRoutesSupportAsymmetricAndIngressOnlyLinks` |
| `router_typed_routes_can_target_one_or_many_sides` | `tests/router/routing_discovery_runtime_routes_test.cpp:RoutingDiscoveryRuntimeRoutes.RouterTypedRoutesCanTargetOneOrManySides` |
| `network_variables_reach_all_discovered_owner_segments` | `tests/router/routing_discovery_runtime_routes_test.cpp:RoutingDiscoveryRuntimeRoutes.NetworkVariablesReachAllDiscoveredOwnerSegments` |
| `detailed_endpoint_topology_cannot_narrow_managed_variable_segments` | `tests/router/routing_discovery_runtime_routes_test.cpp:RoutingDiscoveryRuntimeRoutes.DetailedEndpointTopologyCannotNarrowManagedVariableSegments` |
| `explicit_ingress_fanout_crosses_both_router_egress_sides` | `tests/router/routing_discovery_runtime_routes_test.cpp:RoutingDiscoveryRuntimeRoutes.ExplicitIngressFanoutCrossesBothRouterEgressSides` |
| `router_typed_routes_still_respect_base_route_disables` | `tests/router/routing_discovery_runtime_routes_test.cpp:RoutingDiscoveryRuntimeRoutes.RouterTypedRoutesStillRespectBaseRouteDisables` |
| `router_weighted_route_mode_splits_discovered_paths_by_weight` | `tests/router/routing_discovery_runtime_routes_test.cpp:RoutingDiscoveryRuntimeRoutes.RouterWeightedRouteModeSplitsDiscoveredPathsByWeight` |
| `router_discovery_defaults_to_adaptive_load_balancing` | `tests/router/routing_discovery_runtime_routes_test.cpp:RoutingDiscoveryRuntimeRoutes.RouterDiscoveryDefaultsToAdaptiveLoadBalancing` |

### `src/tests/router_tests/discovery_tests/runtime_stats.rs`

| upstream test | C++ port |
| --- | --- |
| `router_exports_runtime_stats_with_route_and_type_details` | `tests/router/routing_discovery_runtime_stats_test.cpp:RoutingDiscoveryRuntimeStats.RouterExportsRuntimeStatsWithRouteAndTypeDetails` |
| `relay_exports_runtime_stats_with_route_and_bandwidth_details` | `tests/router/routing_discovery_runtime_stats_test.cpp:RoutingDiscoveryRuntimeStats.RelayExportsRuntimeStatsWithRouteAndBandwidthDetails` |
| `router_runtime_stats_track_ingress_local_handler_failures_and_relayed_rx` | `tests/router/routing_discovery_runtime_stats_test.cpp:RoutingDiscoveryRuntimeStats.RouterRuntimeStatsTrackIngressLocalHandlerFailuresAndRelayedRx` |
| `relay_runtime_stats_track_tx_failures_and_retries` | `tests/router/routing_discovery_runtime_stats_test.cpp:RoutingDiscoveryRuntimeStats.RelayRuntimeStatsTrackTxFailuresAndRetries` |

### `src/tests/router_tests/discovery_tests/slow_links.rs`

| upstream test | C++ port |
| --- | --- |
| `link_probe_samples_seed_adaptive_capacity_without_sending_probe_frames` | `tests/router/routing_discovery_slow_links_test.cpp:RoutingDiscoverySlowLinks.LinkProbeSamplesSeedAdaptiveCapacityWithoutSendingProbeFrames` |
| `slow_links_get_only_liveness_between_topology_changes` | `tests/router/routing_discovery_slow_links_test.cpp:RoutingDiscoverySlowLinks.SlowLinksGetOnlyLivenessBetweenTopologyChanges` |
| `topology_change_sends_only_incremental_route_summary_on_slow_link` | `tests/router/routing_discovery_slow_links_test.cpp:RoutingDiscoverySlowLinks.TopologyChangeSendsOnlyIncrementalRouteSummaryOnSlowLink` |
| `enabling_network_variable_forces_fresh_slow_link_advertisement` | `tests/router/routing_discovery_slow_links_test.cpp:RoutingDiscoverySlowLinks.EnablingNetworkVariableForcesFreshSlowLinkAdvertisement` |
| `newly_discovered_variable_owner_gets_only_the_cached_latest_value` | `tests/router/routing_discovery_slow_links_test.cpp:RoutingDiscoverySlowLinks.NewlyDiscoveredVariableOwnerGetsOnlyTheCachedLatestValue` |
| `relay_slow_links_get_only_liveness_between_topology_changes` | `tests/router/routing_discovery_slow_links_test.cpp:RoutingDiscoverySlowLinks.RelaySlowLinksGetOnlyLivenessBetweenTopologyChanges` |
| `timesync_announces_throttle_only_the_measured_slow_side` | `tests/router/routing_discovery_slow_links_test.cpp:RoutingDiscoverySlowLinks.TimesyncAnnouncesThrottleOnlyTheMeasuredSlowSide` |

### `src/tests/router_tests/discovery_tests/snapshots.rs`

| upstream test | C++ port |
| --- | --- |
| `router_exports_topology_and_adaptive_discovery_schedule` | `tests/router/routing_discovery_snapshots_test.cpp:RoutingDiscoverySnapshots.RouterExportsTopologyAndAdaptiveDiscoverySchedule` |
| `router_does_not_stack_periodic_discovery_behind_an_unacked_snapshot` | `tests/router/routing_discovery_snapshots_test.cpp:RoutingDiscoverySnapshots.RouterDoesNotStackPeriodicDiscoveryBehindAnUnackedSnapshot` |
| `router_unacked_schema_blocks_only_the_affected_side` | `tests/router/routing_discovery_snapshots_test.cpp:RoutingDiscoverySnapshots.RouterUnackedSchemaBlocksOnlyTheAffectedSide` |
| `relay_does_not_stack_periodic_discovery_behind_an_unacked_snapshot` | `tests/router/routing_discovery_snapshots_test.cpp:RoutingDiscoverySnapshots.RelayDoesNotStackPeriodicDiscoveryBehindAnUnackedSnapshot` |
| `relay_unacked_schema_blocks_only_the_affected_side` | `tests/router/routing_discovery_snapshots_test.cpp:RoutingDiscoverySnapshots.RelayUnackedSchemaBlocksOnlyTheAffectedSide` |
| `router_exports_board_graph_and_tracks_transitive_endpoint_holders` | `tests/router/routing_discovery_snapshots_test.cpp:RoutingDiscoverySnapshots.RouterExportsBoardGraphAndTracksTransitiveEndpointHolders` |
| `discovery_leave_prunes_client_topology_and_stats_immediately` | `tests/router/routing_discovery_snapshots_test.cpp:RoutingDiscoverySnapshots.DiscoveryLeavePrunesClientTopologyAndStatsImmediately` |
| `router_remove_side_stops_transmit_and_rejects_removed_ingress` | `tests/router/routing_discovery_snapshots_test.cpp:RoutingDiscoverySnapshots.RouterRemoveSideStopsTransmitAndRejectsRemovedIngress` |
| `router_remove_side_updates_discovery_routes_and_announces_remaining_topology` | `tests/router/routing_discovery_snapshots_test.cpp:RoutingDiscoverySnapshots.RouterRemoveSideUpdatesDiscoveryRoutesAndAnnouncesRemainingTopology` |
| `router_can_suppress_detailed_topology_on_a_constrained_side` | `tests/router/routing_discovery_snapshots_test.cpp:RoutingDiscoverySnapshots.RouterCanSuppressDetailedTopologyOnAConstrainedSide` |

### `src/tests/router_tests/mod.rs`

| upstream test | C++ port |
| --- | --- |
| `user_cannot_register_discovery_endpoint_handler` | `tests/router/routing_router_tests_test.cpp:RoutingRouterTestsDeathTest.UserCannotRegisterDiscoveryEndpointHandler` |
| `user_cannot_register_timesync_endpoint_handler` | `tests/router/routing_router_tests_test.cpp:RoutingRouterTestsDeathTest.UserCannotRegisterTimesyncEndpointHandler` |
| `relay_mode_retransmits_when_remote_endpoint_present` | `tests/router/routing_router_tests_test.cpp:RoutingRouterTests.RelayModeRetransmitsWhenRemoteEndpointPresent` |
| `queued_packed_ingress_retries_side_tx_and_relays_between_router_sides` | `tests/router/routing_router_tests_test.cpp:RoutingRouterTests.QueuedPackedIngressRetriesSideTxAndRelaysBetweenRouterSides` |
| `disabled_route_prevents_retransmit_on_receive` | `tests/router/routing_router_tests_test.cpp:RoutingRouterTests.DisabledRoutePreventsRetransmitOnReceive` |
| `receive_dedupes_identical_packed_frames` | `tests/router/routing_router_tests_test.cpp:RoutingRouterTests.ReceiveDedupesIdenticalPackedFrames` |
| `rx_packed_delivers_to_packed_handlers` | `tests/router/routing_router_tests_test.cpp:RoutingRouterTests.RxPackedDeliversToPackedHandlers` |

### `src/tests/router_tests/schema_sync_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `discovery_schema_packet_roundtrips_and_merges_new_entries` | `tests/router/routing_schema_sync_test.cpp:RoutingSchemaSync.DiscoverySchemaPacketRoundtripsAndMergesNewEntries` |
| `decoded_schema_is_owned_until_it_fits_the_registry_budget` | `tests/router/routing_schema_sync_test.cpp:RoutingSchemaSync.DecodedSchemaIsOwnedUntilItFitsTheRegistryBudget` |
| `schema_registry_counts_against_router_shared_queue_budget` | `tests/router/routing_schema_sync_test.cpp:RoutingSchemaSync.SchemaRegistryCountsAgainstRouterSharedQueueBudget` |
| `endpoint_handler_registration_creates_missing_endpoint` | `tests/router/routing_schema_sync_test.cpp:RoutingSchemaSync.EndpointHandlerRegistrationCreatesMissingEndpoint` |
| `runtime_schema_auto_ids_are_searchable_exported_and_removable` | `tests/router/routing_schema_sync_test.cpp:RoutingSchemaSync.RuntimeSchemaAutoIdsAreSearchableExportedAndRemovable` |
| `runtime_json_bytes_and_file_seed_schema_metadata` | `tests/router/routing_schema_sync_test.cpp:RoutingSchemaSync.RuntimeJsonBytesAndFileSeedSchemaMetadata` |
| `endpoint_registration_conflicts_and_endpoint_removal_are_validated` | `tests/router/routing_schema_sync_test.cpp:RoutingSchemaSync.EndpointRegistrationConflictsAndEndpointRemovalAreValidated` |
| `schema_entries_can_be_named_described_used_by_handlers_and_removed` | `tests/router/routing_schema_sync_test.cpp:RoutingSchemaSync.SchemaEntriesCanBeNamedDescribedUsedByHandlersAndRemoved` |
| `data_type_registration_rejects_different_shape_for_existing_id` | `tests/router/routing_schema_sync_test.cpp:RoutingSchemaSync.DataTypeRegistrationRejectsDifferentShapeForExistingId` |
| `conflicting_schema_type_layout_resolves_deterministically` | `tests/router/routing_schema_sync_test.cpp:RoutingSchemaSync.ConflictingSchemaTypeLayoutResolvesDeterministically` |
| `inline_wire_shape_keeps_old_payload_decodable_after_layout_change` | `tests/router/routing_schema_sync_test.cpp:RoutingSchemaSync.InlineWireShapeKeepsOldPayloadDecodableAfterLayoutChange` |
| `conflicting_schema_endpoint_identity_is_rejected_without_replacing_local` | `tests/router/routing_schema_sync_test.cpp:RoutingSchemaSync.ConflictingSchemaEndpointIdentityIsRejectedWithoutReplacingLocal` |

### `src/tests/router_tests/timesync_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `timesync_request_roundtrip` | `tests/router/timesync_tests_test.cpp:TimesyncTests.timesync_request_roundtrip` |
| `timesync_response_roundtrip` | `tests/router/timesync_tests_test.cpp:TimesyncTests.timesync_response_roundtrip` |
| `timesync_offset_delay_math` | `tests/router/timesync_tests_test.cpp:TimesyncTests.timesync_offset_delay_math` |

### `src/tests/router_unit_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `cow_discovery_rejected_growth_keeps_original_graph_and_routes` | `tests/router/routing_router_unit_tests_test.cpp:RoutingRouterUnitTests.CowDiscoveryRejectedGrowthKeepsOriginalGraphAndRoutes` |
| `canonical_queued_cost_propagates_max_without_outer_wrap` | `tests/router/routing_router_unit_tests_test.cpp:RoutingRouterUnitTests.CanonicalQueuedCostPropagatesMaxWithoutOuterWrap` |
| `string_sort_capacity_duplicates_preserve_tracked_budget_and_release` | `tests/router/routing_router_unit_tests_test.cpp:RoutingRouterUnitTests.StringSortCapacityDuplicatesPreserveTrackedBudgetAndRelease` |

### `src/tests/schema_bound_receipt_relay.rs`

| upstream test | C++ port |
| --- | --- |
| `actual_relay_owned_schema_accepts_publisher_bound_receipt_without_local_service_authority` | `tests/router/relay_schema_bound_receipt_test.cpp:RelaySchemaBoundReceipt.ActualRelayOwnedSchemaAcceptsPublisherBoundReceiptWithoutLocalServiceAuthority` |

### `src/tests/schema_bound_receipt_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `two_independent_publishers_same_seq_cannot_retire_each_other` | `tests/router/reliable_schema_bound_receipt_test.cpp:ReliableSchemaBoundReceipt.TwoIndependentPublishersSameSeqCannotRetireEachOther`<br>`tests/router/rx_schema_bound_receipt_test.cpp:RxSchemaBoundReceipt.TwoIndependentPublishersSameSeqCannotRetireEachOther` |
| `invalid_schema_keeps_one_reserved_owner_and_later_good_retry_succeeds` | `tests/router/reliable_schema_bound_receipt_test.cpp:ReliableSchemaBoundReceipt.InvalidSchemaKeepsOneReservedOwnerAndLaterGoodRetrySucceeds`<br>`tests/router/rx_schema_bound_receipt_test.cpp:RxSchemaBoundReceipt.InvalidSchemaKeepsOneReservedOwnerAndLaterGoodRetrySucceeds` |
| `shared_to_single_is_sticky_and_remove_side_destroys_the_owner` | `tests/router/reliable_schema_bound_receipt_test.cpp:ReliableSchemaBoundReceipt.SharedToSingleIsStickyAndRemoveSideDestroysTheOwner`<br>`tests/router/rx_schema_bound_receipt_test.cpp:RxSchemaBoundReceipt.SharedToSingleIsStickyAndRemoveSideDestroysTheOwner` |
| `valid_max_sequence_does_not_become_a_mode_sentinel` | `tests/router/reliable_schema_bound_receipt_test.cpp:ReliableSchemaBoundReceipt.ValidMaxSequenceDoesNotBecomeAModeSentinel`<br>`tests/router/rx_schema_bound_receipt_test.cpp:RxSchemaBoundReceipt.ValidMaxSequenceDoesNotBecomeAModeSentinel` |
| `cold_logical_admission_refusal_never_owns_a_receipt` | `tests/router/reliable_schema_bound_receipt_test.cpp:ReliableSchemaBoundReceipt.ColdLogicalAdmissionRefusalNeverOwnsAReceipt`<br>`tests/router/rx_schema_bound_receipt_test.cpp:RxSchemaBoundReceipt.ColdLogicalAdmissionRefusalNeverOwnsAReceipt` |
| `old_reserved_owner_cannot_commit_after_real_side_remove_readd` | `tests/router/reliable_schema_bound_receipt_test.cpp:ReliableSchemaBoundReceipt.OldReservedOwnerCannotCommitAfterRealSideRemoveReadd`<br>`tests/router/rx_schema_bound_receipt_test.cpp:RxSchemaBoundReceipt.OldReservedOwnerCannotCommitAfterRealSideRemoveReadd` |
| `existing_rx_row_layout_and_logical_charge_are_measured` | `tests/router/reliable_schema_bound_receipt_test.cpp:ReliableSchemaBoundReceipt.ExistingRxRowLayoutAndLogicalChargeAreMeasured`<br>`tests/router/rx_schema_bound_receipt_test.cpp:RxSchemaBoundReceipt.ExistingRxRowLayoutAndLogicalChargeAreMeasured` |
| `reliable_schema_lost_data_and_receipt_keep_exact_original_until_retirement` | `tests/router/reliable_schema_bound_receipt_test.cpp:ReliableSchemaBoundReceipt.ReliableSchemaLostDataAndReceiptKeepExactOriginalUntilRetirement`<br>`tests/router/rx_schema_bound_receipt_test.cpp:RxSchemaBoundReceipt.ReliableSchemaLostDataAndReceiptKeepExactOriginalUntilRetirement` |

### `src/tests/schema_prefix_admission.rs`

| upstream test | C++ port |
| --- | --- |
| `two_slot_full_announce_and_schema_request_recover_without_repeating_prefix` | `tests/router/routing_schema_prefix_admission_test.cpp:RoutingSchemaPrefixAdmission.TwoSlotFullAnnounceAndSchemaRequestRecoverWithoutRepeatingPrefix` |
| `multiple_sides_with_refused_schema_keep_independent_generation_intents` | `tests/router/routing_schema_prefix_admission_test.cpp:RoutingSchemaPrefixAdmission.MultipleSidesWithRefusedSchemaKeepIndependentGenerationIntents` |
| `clear_and_restart_during_catalog_build_rejects_the_stale_generation` | `tests/router/routing_schema_prefix_admission_test.cpp:RoutingSchemaPrefixAdmission.ClearAndRestartDuringCatalogBuildRejectsTheStaleGeneration` |
| `clear_racing_atomic_catalog_admission_cannot_leave_an_orphan` | `tests/router/routing_schema_prefix_admission_test.cpp:RoutingSchemaPrefixAdmission.ClearRacingAtomicCatalogAdmissionCannotLeaveAnOrphan` |
| `waiting_catalog_respects_policy_without_allocating_and_recovers_after_allow` | `tests/router/routing_schema_prefix_admission_test.cpp:RoutingSchemaPrefixAdmission.WaitingCatalogRespectsPolicyWithoutAllocatingAndRecoversAfterAllow` |
| `generation_counter_exhaustion_never_wraps_or_reuses_an_old_claim` | `tests/router/routing_schema_prefix_admission_test.cpp:RoutingSchemaPrefixAdmission.GenerationCounterExhaustionNeverWrapsOrReusesAnOldClaim` |
| `coalesced_explicit_announce_cannot_rearm_an_already_admitted_prefix` | `tests/router/routing_schema_prefix_admission_test.cpp:RoutingSchemaPrefixAdmission.CoalescedExplicitAnnounceCannotRearmAnAlreadyAdmittedPrefix` |
| `old_prefix_payload_cannot_enqueue_after_clear_and_new_generation` | `tests/router/routing_schema_prefix_admission_test.cpp:RoutingSchemaPrefixAdmission.OldPrefixPayloadCannotEnqueueAfterClearAndNewGeneration` |
| `continuously_refilled_bulk_cannot_block_catalog_priority_admission` | `tests/router/routing_schema_prefix_admission_test.cpp:RoutingSchemaPrefixAdmission.ContinuouslyRefilledBulkCannotBlockCatalogPriorityAdmission` |
| `topology_and_catalog_recover_under_protected_refill_with_existing_eviction_policy` | `tests/router/routing_schema_prefix_admission_test.cpp:RoutingSchemaPrefixAdmission.TopologyAndCatalogRecoverUnderProtectedRefillWithExistingEvictionPolicy` |
| `genuine_prefix_build_refusal_preserves_intent_until_memory_recovers` | `tests/router/routing_schema_prefix_admission_test.cpp:RoutingSchemaPrefixAdmission.GenuinePrefixBuildRefusalPreservesIntentUntilMemoryRecovers` |

### `src/tests/schema_receive_progress.rs`

| upstream test | C++ port |
| --- | --- |
| `captured_same_peer_progress_defers_redundant_schema_request_until_complete` | `tests/router/routing_schema_receive_progress_test.cpp:RoutingSchemaReceiveProgress.CapturedSamePeerProgressDefersRedundantSchemaRequestUntilComplete` |
| `duplicates_stall_and_expiry_resume_the_original_due_recovery` | `tests/router/routing_schema_receive_progress_test.cpp:RoutingSchemaReceiveProgress.DuplicatesStallAndExpiryResumeTheOriginalDueRecovery` |
| `unrelated_peer_or_transfer_cannot_defer_schema_recovery` | `tests/router/routing_schema_receive_progress_test.cpp:RoutingSchemaReceiveProgress.UnrelatedPeerOrTransferCannotDeferSchemaRecovery` |
| `restart_without_first_chunk_and_corrupt_fragment_keep_recovery` | `tests/router/routing_schema_receive_progress_test.cpp:RoutingSchemaReceiveProgress.RestartWithoutFirstChunkAndCorruptFragmentKeepRecovery` |
| `audit_captured_can_schema_peers` (`#[ignore]`) | `tests/router/routing_schema_receive_progress_test.cpp:RoutingSchemaReceiveProgress.DISABLED_AuditCapturedCanSchemaPeers` |
| `progressive_catalog_closed_loop_avoids_a_second_full_response` | `tests/router/routing_schema_receive_progress_test.cpp:RoutingSchemaReceiveProgress.ProgressiveCatalogClosedLoopAvoidsASecondFullResponse` |

### `src/tests/schema_response_admission/partial_schema_turns.rs`

| upstream test | C++ port |
| --- | --- |
| `refused_reliable_replay_keeps_priority_ahead_of_partial_schema` | `tests/router/routing_schema_response_admission_test.cpp:RoutingSchemaResponseAdmission.RefusedReliableReplayKeepsPriorityAheadOfPartialSchema` |
| `refused_ordinary_turn_survives_until_admission_during_partial_schema` | `tests/router/routing_schema_response_admission_test.cpp:RoutingSchemaResponseAdmission.RefusedOrdinaryTurnSurvivesUntilAdmissionDuringPartialSchema` |
| `refused_turn_cannot_overwrite_reentrant_side_admission` | `tests/router/routing_schema_response_admission_test.cpp:RoutingSchemaResponseAdmission.RefusedTurnCannotOverwriteReentrantSideAdmission` |
| `unrelated_nested_admission_does_not_credit_selected_dispatch` | `tests/router/routing_schema_response_admission_test.cpp:RoutingSchemaResponseAdmission.UnrelatedNestedAdmissionDoesNotCreditSelectedDispatch` |
| `refused_turn_cannot_roll_back_reentrant_clear` | `tests/router/routing_schema_response_admission_test.cpp:RoutingSchemaResponseAdmission.RefusedTurnCannotRollBackReentrantClear` |
| `one_partial_schema_request_completes_without_inventing_another_generation` | `tests/router/routing_schema_response_admission_test.cpp:RoutingSchemaResponseAdmission.OnePartialSchemaRequestCompletesWithoutInventingAnotherGeneration` |
| `owed_radio_progress_survives_continuously_ready_reentrant_metadata` | `tests/router/routing_schema_response_admission_test.cpp:RoutingSchemaResponseAdmission.OwedRadioProgressSurvivesContinuouslyReadyReentrantMetadata` |
| `lost_partial_schema_owner_can_recover_after_clear_eviction_or_readmission_failure` | `tests/router/routing_schema_response_admission_test.cpp:RoutingSchemaResponseAdmission.LostPartialSchemaOwnerCanRecoverAfterClearEvictionOrReadmissionFailure` |

### `src/tests/schema_response_admission/response_queue.rs`

| upstream test | C++ port |
| --- | --- |
| `full_general_transport_does_not_hide_a_free_receipt_slot` | `tests/router/routing_schema_response_admission_test.cpp:RoutingSchemaResponseAdmission.FullGeneralTransportDoesNotHideAFreeReceiptSlot` |
| `schema_request_capture_burst_has_one_active_and_one_pending_response` | `tests/router/routing_schema_response_admission_test.cpp:RoutingSchemaResponseAdmission.SchemaRequestCaptureBurstHasOneActiveAndOnePendingResponse` |
| `schema_response_failures_retain_pending_without_growing_the_queue` | `tests/router/routing_schema_response_admission_test.cpp:RoutingSchemaResponseAdmission.SchemaResponseFailuresRetainPendingWithoutGrowingTheQueue` |
| `schema_response_partial_fragments_survive_bursts_and_refresh_only_at_start` | `tests/router/routing_schema_response_admission_test.cpp:RoutingSchemaResponseAdmission.SchemaResponsePartialFragmentsSurviveBurstsAndRefreshOnlyAtStart` |
| `schema_response_queue_admission_failure_is_retried` | `tests/router/routing_schema_response_admission_test.cpp:RoutingSchemaResponseAdmission.SchemaResponseQueueAdmissionFailureIsRetried` |
| `coalesced_restarts_receive_full_headers_after_pending_dispatch` | `tests/router/routing_schema_response_admission_test.cpp:RoutingSchemaResponseAdmission.CoalescedRestartsReceiveFullHeadersAfterPendingDispatch` |

### `src/tests/scoped_schema_recovery_audit/recovery_transport.rs`

| upstream test | C++ port |
| --- | --- |
| `scoped_request_reassembles_before_response_on_small_sdt_transport` | `tests/router/routing_scoped_schema_recovery_test.cpp:RoutingScopedSchemaRecovery.ScopedRequestReassemblesBeforeResponseOnSmallSdtTransport` |
| `zero_source_alias_keeps_legacy_recovery_without_poisoning_other_peers` | `tests/router/routing_scoped_schema_recovery_test.cpp:RoutingScopedSchemaRecovery.ZeroSourceAliasKeepsLegacyRecoveryWithoutPoisoningOtherPeers` |
| `finite_192_byte_shared_medium_completes_missing_catalog_without_known_reply` | `tests/router/routing_scoped_schema_recovery_test.cpp:RoutingScopedSchemaRecovery.Finite192ByteSharedMediumCompletesMissingCatalogWithoutKnownReply` |
| `excluded_router_and_relay_still_forward_scoped_request_to_downstream_target` | `tests/router/routing_scoped_schema_recovery_test.cpp:RoutingScopedSchemaRecovery.ExcludedRouterAndRelayStillForwardScopedRequestToDownstreamTarget` |
| `throttle_boolean_flags_preserve_all_combinations_and_independent_state` | `tests/router/routing_scoped_schema_recovery_test.cpp:RoutingScopedSchemaRecovery.ThrottleBooleanFlagsPreserveAllCombinationsAndIndependentState` |
| `refused_catalog_backs_off_instead_of_being_requested_forever` | `tests/router/routing_scoped_schema_recovery_test.cpp:RoutingScopedSchemaRecovery.RefusedCatalogBacksOffInsteadOfBeingRequestedForever` |
| `lost_catalog_keeps_the_baseline_recovery_cadence` | `tests/router/routing_scoped_schema_recovery_test.cpp:RoutingScopedSchemaRecovery.LostCatalogKeepsTheBaselineRecoveryCadence` |

### `src/tests/scoped_schema_recovery_audit/scoped_queries.rs`

| upstream test | C++ port |
| --- | --- |
| `scoped_query_recovers_missing_peer_without_repeating_complete_known_catalog` | `tests/router/routing_scoped_schema_recovery_test.cpp:RoutingScopedSchemaRecovery.ScopedQueryRecoversMissingPeerWithoutRepeatingCompleteKnownCatalog` |
| `scoped_rotation_covers_more_than_eight_and_legacy_builder_stays_empty` | `tests/router/routing_scoped_schema_recovery_test.cpp:RoutingScopedSchemaRecovery.ScopedRotationCoversMoreThanEightAndLegacyBuilderStaysEmpty` |
| `scoped_response_matches_current_assigned_and_legacy_address_after_reassignment` | `tests/router/routing_scoped_schema_recovery_test.cpp:RoutingScopedSchemaRecovery.ScopedResponseMatchesCurrentAssignedAndLegacyAddressAfterReassignment` |
| `malformed_unknown_and_empty_scope_keep_legacy_response_semantics` | `tests/router/routing_scoped_schema_recovery_test.cpp:RoutingScopedSchemaRecovery.MalformedUnknownAndEmptyScopeKeepLegacyResponseSemantics` |
| `excluded_scope_does_not_cancel_pending_or_owned_catalog` | `tests/router/routing_scoped_schema_recovery_test.cpp:RoutingScopedSchemaRecovery.ExcludedScopeDoesNotCancelPendingOrOwnedCatalog` |
| `refused_query_keeps_rotation_cursor_and_original_retry_cadence` | `tests/router/routing_scoped_schema_recovery_test.cpp:RoutingScopedSchemaRecovery.RefusedQueryKeepsRotationCursorAndOriginalRetryCadence` |
| `stale_missing_peer_is_removed_and_restarted_topology_requests_again` | `tests/router/routing_scoped_schema_recovery_test.cpp:RoutingScopedSchemaRecovery.StaleMissingPeerIsRemovedAndRestartedTopologyRequestsAgain` |

### `src/tests/sender_identity_match.rs`

| upstream test | C++ port |
| --- | --- |
| `sender_match_named_invalid_unknown_and_discovered_aliases` | `tests/router/routing_sender_identity_test.cpp:RoutingSenderIdentity.SenderMatchNamedInvalidUnknownAndDiscoveredAliases` |
| `sender_match_compact_collisions_fail_closed_while_assigned_owners_match` | `tests/router/routing_sender_identity_test.cpp:RoutingSenderIdentity.SenderMatchCompactCollisionsFailClosedWhileAssignedOwnersMatch` |
| `sender_match_retained_bridge_connections_without_address_advertisement` | `tests/router/routing_sender_identity_test.cpp:RoutingSenderIdentity.SenderMatchRetainedBridgeConnectionsWithoutAddressAdvertisement` |
| `station_match_identifies_a_station_a_board_never_learned` | `tests/router/routing_sender_identity_test.cpp:RoutingSenderIdentity.StationMatchIdentifiesAStationABoardNeverLearned` |
| `station_match_refuses_a_compact_identity_another_known_name_shares` | `tests/router/routing_sender_identity_test.cpp:RoutingSenderIdentity.StationMatchRefusesACompactIdentityAnotherKnownNameShares` |

### `src/tests/shared_chunk_budget_relay.rs`

| upstream test | C++ port |
| --- | --- |
| `shared_chunk_budget_bounds_two_links_together` | `tests/router/relay_shared_chunk_budget_test.cpp:RelaySharedChunkBudget.SharedChunkBudgetBoundsTwoLinksTogether` |
| `shared_chunk_budget_keeps_active_schema_progress_and_bytes` | `tests/router/relay_shared_chunk_budget_test.cpp:RelaySharedChunkBudget.SharedChunkBudgetKeepsActiveSchemaProgressAndBytes` |
| `shared_chunk_budget_duplicate_does_not_grow_or_reclaim` | `tests/router/relay_shared_chunk_budget_test.cpp:RelaySharedChunkBudget.SharedChunkBudgetDuplicateDoesNotGrowOrReclaim` |
| `shared_chunk_budget_expiry_releases_accounting_and_counts_reclaims` | `tests/router/relay_shared_chunk_budget_test.cpp:RelaySharedChunkBudget.SharedChunkBudgetExpiryReleasesAccountingAndCountsReclaims` |
| `shared_chunk_budget_bad_crc_cannot_reclaim_partial_schema` | `tests/router/relay_shared_chunk_budget_test.cpp:RelaySharedChunkBudget.SharedChunkBudgetBadCrcCannotReclaimPartialSchema` |
| `shared_chunk_budget_oversized_metadata_cannot_evict_another_transfer` | `tests/router/relay_shared_chunk_budget_test.cpp:RelaySharedChunkBudget.SharedChunkBudgetOversizedMetadataCannotEvictAnotherTransfer` |
| `shared_chunk_budget_sheds_fast_bulk_before_slow_report_and_control` | `tests/router/relay_shared_chunk_budget_test.cpp:RelaySharedChunkBudget.SharedChunkBudgetShedsFastBulkBeforeSlowReportAndControl` |
| `shared_chunk_budget_same_transfer_id_is_scoped_to_each_link` | `tests/router/relay_shared_chunk_budget_test.cpp:RelaySharedChunkBudget.SharedChunkBudgetSameTransferIdIsScopedToEachLink` |
| `shared_chunk_budget_busy_is_retryable_memory_pressure` | `tests/router/relay_shared_chunk_budget_test.cpp:RelaySharedChunkBudget.SharedChunkBudgetBusyIsRetryableMemoryPressure` |
| `shared_chunk_budget_busy_preserves_already_received_fragments` | `tests/router/relay_shared_chunk_budget_test.cpp:RelaySharedChunkBudget.SharedChunkBudgetBusyPreservesAlreadyReceivedFragments` |

### `src/tests/shared_chunk_budget_router.rs`

| upstream test | C++ port |
| --- | --- |
| `shared_chunk_budget_bounds_two_links_together` | `tests/router/rx_shared_chunk_budget_router_test.cpp:RxSharedChunkBudgetRouter.SharedChunkBudgetBoundsTwoLinksTogether` |
| `shared_chunk_budget_keeps_active_schema_progress_and_bytes` | `tests/router/rx_shared_chunk_budget_router_test.cpp:RxSharedChunkBudgetRouter.SharedChunkBudgetKeepsActiveSchemaProgressAndBytes` |
| `shared_chunk_budget_duplicate_does_not_grow_or_reclaim` | `tests/router/rx_shared_chunk_budget_router_test.cpp:RxSharedChunkBudgetRouter.SharedChunkBudgetDuplicateDoesNotGrowOrReclaim` |
| `shared_chunk_budget_expiry_releases_accounting_and_counts_reclaims` | `tests/router/rx_shared_chunk_budget_router_test.cpp:RxSharedChunkBudgetRouter.SharedChunkBudgetExpiryReleasesAccountingAndCountsReclaims` |
| `shared_chunk_budget_bad_crc_cannot_reclaim_partial_schema` | `tests/router/rx_shared_chunk_budget_router_test.cpp:RxSharedChunkBudgetRouter.SharedChunkBudgetBadCrcCannotReclaimPartialSchema` |
| `shared_chunk_budget_oversized_metadata_cannot_evict_another_transfer` | `tests/router/rx_shared_chunk_budget_router_test.cpp:RxSharedChunkBudgetRouter.SharedChunkBudgetOversizedMetadataCannotEvictAnotherTransfer` |
| `shared_chunk_budget_sheds_fast_bulk_before_slow_report_and_control` | `tests/router/rx_shared_chunk_budget_router_test.cpp:RxSharedChunkBudgetRouter.SharedChunkBudgetShedsFastBulkBeforeSlowReportAndControl` |
| `shared_chunk_budget_same_transfer_id_is_scoped_to_each_link` | `tests/router/rx_shared_chunk_budget_router_test.cpp:RxSharedChunkBudgetRouter.SharedChunkBudgetSameTransferIdIsScopedToEachLink` |
| `shared_chunk_budget_busy_is_retryable_memory_pressure` | `tests/router/rx_shared_chunk_budget_router_test.cpp:RxSharedChunkBudgetRouter.SharedChunkBudgetBusyIsRetryableMemoryPressure` |
| `shared_chunk_budget_busy_preserves_already_received_fragments` | `tests/router/rx_shared_chunk_budget_router_test.cpp:RxSharedChunkBudgetRouter.SharedChunkBudgetBusyPreservesAlreadyReceivedFragments` |
| `metadata_prefers_unknown_partial_and_preserves_known_peer_catalog` | `tests/router/rx_shared_chunk_budget_router_test.cpp:RxSharedChunkBudgetRouter.MetadataPrefersUnknownPartialAndPreservesKnownPeerCatalog` |
| `ordinary_admission_does_not_gain_control_partial_reclamation` | `tests/router/rx_shared_chunk_budget_router_test.cpp:RxSharedChunkBudgetRouter.OrdinaryAdmissionDoesNotGainControlPartialReclamation` |
| `high_priority_application_data_keeps_existing_queue_victim_policy` | `tests/router/rx_shared_chunk_budget_router_test.cpp:RxSharedChunkBudgetRouter.HighPriorityApplicationDataKeepsExistingQueueVictimPolicy` |

### `src/tests/shared_routing_roles.rs`

| upstream test | C++ port |
| --- | --- |
| `relay_role_allocates_no_local_services_and_cannot_originate_application_data` | `tests/router/routing_shared_routing_roles_test.cpp:RoutingSharedRoutingRoles.RelayRoleAllocatesNoLocalServicesAndCannotOriginateApplicationData` |
| `relay_role_forwards_through_shared_engine_and_keeps_protocol_control_enabled` | `tests/router/routing_shared_routing_roles_test.cpp:RoutingSharedRoutingRoles.RelayRoleForwardsThroughSharedEngineAndKeepsProtocolControlEnabled` |
| `repeated_protocol_catalog_cannot_amplify_across_parallel_bridges` | `tests/router/routing_shared_routing_roles_test.cpp:RoutingSharedRoutingRoles.RepeatedProtocolCatalogCannotAmplifyAcrossParallelBridges` |

### `src/tests/side_busy_skip.rs`

| upstream test | C++ port |
| --- | --- |
| `a_refusing_side_does_not_starve_another_side_on_a_slow_cpu` | `tests/router/tx_side_busy_skip_test.cpp:TxSideBusySkip.ARefusingSideDoesNotStarveAnotherSideOnASlowCpu` |
| `a_side_refusing_one_frame_is_still_offered_the_next_of_its_priority` | `tests/router/tx_side_busy_skip_test.cpp:TxSideBusySkip.ASideRefusingOneFrameIsStillOfferedTheNextOfItsPriority` |
| `critical_frames_still_go_first_past_a_busy_side` | `tests/router/tx_side_busy_skip_test.cpp:TxSideBusySkip.CriticalFramesStillGoFirstPastABusySide` |
| `a_side_refusing_one_priority_is_still_offered_another` | `tests/router/tx_side_busy_skip_test.cpp:TxSideBusySkip.ASideRefusingOnePriorityIsStillOfferedAnother` |
| `a_busy_side_takes_a_lower_priority_frame_it_has_room_for_while_another_side_is_busy` | `tests/router/tx_side_busy_skip_test.cpp:TxSideBusySkip.ABusySideTakesALowerPriorityFrameItHasRoomForWhileAnotherSideIsBusy` |

### `src/tests/side_peek.rs`

| upstream test | C++ port |
| --- | --- |
| `a_peeker_classifies_every_frame_a_small_packet_side_emits` | `tests/router/sidefx_side_peek_test.cpp:SidefxSidePeek.APeekerClassifiesEveryFrameASmallPacketSideEmits` |

### `src/tests/side_template_index.rs`

| upstream test | C++ port |
| --- | --- |
| `receive_eviction_matches_transmitter_hash_order_not_wire_id` | `tests/router/relay_side_template_index_test.cpp:RelaySideTemplateIndex.ReceiveEvictionMatchesTransmitterHashOrderNotWireId`<br>`tests/router/sidefx_side_template_index_test.cpp:SidefxSideTemplateIndex.ReceiveEvictionMatchesTransmitterHashOrderNotWireId` |
| `replacing_template_ids_and_hash_aliases_keeps_indices_and_timestamps_consistent` | `tests/router/relay_side_template_index_test.cpp:RelaySideTemplateIndex.ReplacingTemplateIdsAndHashAliasesKeepsIndicesAndTimestampsConsistent`<br>`tests/router/sidefx_side_template_index_test.cpp:SidefxSideTemplateIndex.ReplacingTemplateIdsAndHashAliasesKeepsIndicesAndTimestampsConsistent` |

### `src/tests/silent_station_sim.rs`

| upstream test | C++ port |
| --- | --- |
| `a_silent_station_does_not_stall_frames_to_the_other` | `tests/router/routing_silent_station_test.cpp:RoutingSilentStation.ASilentStationDoesNotStallFramesToTheOther` |

### `src/tests/tests2.rs`

| upstream test | C++ port |
| --- | --- |
| `pack_roundtrip_gps` | `tests/unit/packet_test.cpp:PacketTests2.PackRoundtripGps` |
| `header_string_matches_expectation` | `tests/unit/packet_test.cpp:PacketTests2.HeaderStringMatchesExpectation` |
| `packet_to_string_formats_floats` | `tests/unit/packet_test.cpp:PacketTests2.PacketToStringFormatsFloats` |
| `router_sends_and_receives` | `tests/router/routing_tests2_test.cpp:RoutingTests2.RouterSendsAndReceives` |
| `router_load_balancing_smoke_exercises_public_runtime_controls` | `tests/router/routing_tests2_test.cpp:RoutingTests2.RouterLoadBalancingSmokeExercisesPublicRuntimeControls` |
| `relay_load_balancing_smoke_exercises_public_runtime_controls` | `tests/router/routing_tests2_test.cpp:RoutingTests2.RelayLoadBalancingSmokeExercisesPublicRuntimeControls` |
| `discovery_prefers_direct_topology_path_over_reflected_route` | `tests/router/routing_tests2_test.cpp:RoutingTests2.DiscoveryPrefersDirectTopologyPathOverReflectedRoute` |
| `relay_explicit_fanout_overrides_adaptive_discovery_selection` | `tests/router/routing_tests2_test.cpp:RoutingTests2.RelayExplicitFanoutOverridesAdaptiveDiscoverySelection` |
| `queued_roundtrip_between_two_routers` | `tests/router/routing_tests2_test.cpp:RoutingTests2.QueuedRoundtripBetweenTwoRouters` |
| `queued_self_delivery_via_receive_queue` | `tests/router/routing_tests2_test.cpp:RoutingTests2.QueuedSelfDeliveryViaReceiveQueue` |

### `src/tests/tests_extra.rs`

| upstream test | C++ port |
| --- | --- |
| `error_enum_code_roundtrip_and_strings` | `tests/unit/packet_test.cpp:PacketExtra.ErrorEnumCodeRoundtripAndStrings` |
| `unpack_header_only_short_buffer_fails` | `tests/unit/packet_test.cpp:PacketExtra.UnpackHeaderOnlyShortBufferFails` |
| `header_size_is_prefix_of_wire_image` | `tests/unit/packet_test.cpp:PacketExtra.HeaderSizeIsPrefixOfWireImage` |
| `packer_is_canonical_roundtrip` | `tests/unit/packet_test.cpp:PacketExtra.PackerIsCanonicalRoundtrip` |
| `pack_unpack_roundtrip_matches_packet_identity` | `tests/unit/packet_test.cpp:PacketExtra.PackUnpackRoundtripMatchesPacketIdentity` |
| `packer_varint_scalars_grow_as_expected` | `tests/unit/packet_test.cpp:PacketExtra.PackerVarintScalarsGrowAsExpected` |
| `endpoints_bitpack_roundtrip_many_and_extremes` | `tests/unit/packet_test.cpp:PacketExtra.EndpointsBitpackRoundtripManyAndExtremes` |
| `peek_envelope_matches_full_parse_on_large_values` | `tests/unit/packet_test.cpp:PacketExtra.PeekEnvelopeMatchesFullParseOnLargeValues` |
| `corrupt_endpoint_bits_yields_bad_endpoint_error` | `tests/unit/packet_test.cpp:PacketExtra.CorruptEndpointBitsYieldsBadEndpointError` |
| `header_size_is_prefix_and_less_than_total` | `tests/unit/packet_test.cpp:PacketExtra.HeaderSizeIsPrefixAndLessThanTotal` |
| `data_as_utf8_ref_trims_trailing_nuls` | `tests/unit/packet_test.cpp:PacketExtra.DataAsUtf8RefTrimsTrailingNuls` |
| `clear_queues_prevents_further_processing` | `tests/router/tx_tests_extra_test.cpp:TxTestsExtra.ClearQueuesPreventsFurtherProcessing` |
| `local_handler_retry_attempts_are_three` | `tests/router/tx_tests_extra_test.cpp:TxTestsExtra.LocalHandlerRetryAttemptsAreThree` |
| `from_f32_slice_builds_valid_packet` | `tests/unit/packet_test.cpp:PacketExtra.FromF32SliceBuildsValidPacket` |
| `from_none_slice_builds_valid_packet` | `tests/unit/packet_test.cpp:PacketExtra.FromNoneSliceBuildsValidPacket` |
| `ordinary_application_names_share_the_same_routing_and_receipt_contract` | `tests/router/tx_tests_extra_test.cpp:TxTestsExtra.OrdinaryApplicationNamesShareTheSameRoutingAndReceiptContract` |
| `unpack_header_only_then_full_parse_matches` | `tests/unit/packet_test.cpp:PacketExtra.UnpackHeaderOnlyThenFullParseMatches` |
| `tx_failure_emits_error_to_local_endpoints` | `tests/router/tx_tests_extra_test.cpp:TxTestsExtra.TxFailureEmitsErrorToLocalEndpoints` |

### `src/tests/tests_more.rs`

| upstream test | C++ port |
| --- | --- |
| `packet_validate_rejects_empty_endpoints_and_size_mismatch` | `tests/unit/packet_more_test.cpp:PacketMore.PacketValidateRejectsEmptyEndpointsAndSizeMismatch` |
| `enum_conversion_bounds_and_rejections` | `tests/unit/packet_more_test.cpp:PacketMore.EnumConversionBoundsAndRejections` |
| `packet_wire_size_matches_packed_len` | `tests/unit/packet_more_test.cpp:PacketMore.PacketWireSizeMatchesPackedLen` |
| `schema_default_endpoints_omit_wire_bitmap_but_custom_endpoints_keep_it` | `tests/unit/packet_more_test.cpp:PacketMore.SchemaDefaultEndpointsOmitWireBitmapButCustomEndpointsKeepIt` |
| `compact_reliable_header_roundtrips_and_shrinks_data_frames` | `tests/unit/packet_more_test.cpp:PacketMore.CompactReliableHeaderRoundtripsAndShrinksDataFrames` |
| `compact_reliable_ack_and_owned_rewrite_roundtrip` | `tests/unit/packet_more_test.cpp:PacketMore.CompactReliableAckAndOwnedRewriteRoundtrip` |
| `packed_only_handlers_do_not_unpack` | `tests/router/rx_tests_more_test.cpp:RxTestsMore.PackedOnlyHandlersDoNotUnpack` |
| `packet_handlers_trigger_single_unpack_and_fan_out` | `tests/router/rx_tests_more_test.cpp:RxTestsMore.PacketHandlersTriggerSingleUnpackAndFanOut` |
| `send_avoids_packing_when_only_local_packet_handlers_exist` | `tests/router/rx_tests_more_test.cpp:RxTestsMore.SendAvoidsPackingWhenOnlyLocalPacketHandlersExist` |
| `receive_direct_packet_invokes_handlers` | `tests/router/rx_tests_more_test.cpp:RxTestsMore.ReceiveDirectPacketInvokesHandlers` |
| `error_payload_is_truncated_to_meta_size` | `tests/router/rx_tests_more_test.cpp:RxTestsMore.ErrorPayloadIsTruncatedToMetaSize` |
| `encode_slice_le_u16_and_f64` | `tests/router/rx_logging_isr_test.cpp:RxLogging.EncodeSliceLeU16AndF64` |
| `test_payload_len_for_respects_element_width` | `tests/unit/packet_more_test.cpp:PacketMore.TestPayloadLenForRespectsElementWidth` |
| `unpack_packet_rejects_overflowed_varint` | `tests/unit/packet_more_test.cpp:PacketMore.UnpackPacketRejectsOverflowedVarint` |
| `pack_packet_is_order_invariant_for_endpoints` | `tests/unit/packet_more_test.cpp:PacketMore.PackPacketIsOrderInvariantForEndpoints` |
| `process_all_queues_timeout_zero_handles_large_queues` | `tests/router/rx_tests_more_test.cpp:RxTestsMore.ProcessAllQueuesTimeoutZeroHandlesLargeQueues` |

### `src/tests/timeout_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `process_all_queues_timeout_zero_drains_fully` | `tests/router/tx_timeout_test.cpp:TxTimeout.ProcessAllQueuesTimeoutZeroDrainsFully` |
| `process_all_queues_respects_nonzero_timeout_budget_one_receive_one_send` | `tests/router/tx_timeout_test.cpp:TxTimeout.ProcessAllQueuesRespectsNonzeroTimeoutBudgetOneReceiveOneSend` |
| `process_all_queues_respects_nonzero_timeout_budget_two_receive_one_send` | `tests/router/tx_timeout_test.cpp:TxTimeout.ProcessAllQueuesRespectsNonzeroTimeoutBudgetTwoReceiveOneSend` |
| `process_all_queues_handles_u64_wraparound` | `tests/router/tx_timeout_test.cpp:TxTimeout.ProcessAllQueuesHandlesU64Wraparound` |
| `process_all_queues_timeout_does_not_starve_rx_after_slow_tx` | `tests/router/tx_timeout_test.cpp:TxTimeout.ProcessAllQueuesTimeoutDoesNotStarveRxAfterSlowTx` |

### `src/tests/timesync_hierarchy.rs`

| upstream test | C++ port |
| --- | --- |
| `consumer_behind_relay_steps_from_uptime_to_utc` | `tests/router/timesync_hierarchy_test.cpp:TimesyncHierarchy.consumer_behind_relay_steps_from_uptime_to_utc` |
| `utc_propagates_through_two_relays` | `tests/router/timesync_hierarchy_test.cpp:TimesyncHierarchy.utc_propagates_through_two_relays` |
| `utc_source_beats_earlier_uptime_source` | `tests/router/timesync_hierarchy_test.cpp:TimesyncHierarchy.utc_source_beats_earlier_uptime_source` |
| `relays_time_out_to_unanchored_without_a_loop` | `tests/router/timesync_hierarchy_test.cpp:TimesyncHierarchy.relays_time_out_to_unanchored_without_a_loop` |
| `downstream_announce_naming_this_node_is_never_selected` | `tests/router/timesync_hierarchy_test.cpp:TimesyncHierarchy.downstream_announce_naming_this_node_is_never_selected` |
| `qualified_priority_word_orders_like_its_quality_and_reads_legacy_conservatively` | `tests/router/timesync_hierarchy_test.cpp:TimesyncHierarchy.qualified_priority_word_orders_like_its_quality_and_reads_legacy_conservatively` |
| `legacy_source_is_followed_and_re_served_at_the_next_stratum` | `tests/router/timesync_hierarchy_test.cpp:TimesyncHierarchy.legacy_source_is_followed_and_re_served_at_the_next_stratum` |
| `targeted_requests_are_answered_only_by_their_target` | `tests/router/timesync_hierarchy_test.cpp:TimesyncHierarchy.targeted_requests_are_answered_only_by_their_target` |
| `hop_by_hop_sync_does_not_add_traffic_to_the_upstream_link` | `tests/router/timesync_hierarchy_test.cpp:TimesyncHierarchy.hop_by_hop_sync_does_not_add_traffic_to_the_upstream_link` |

### `src/tests/timesync_interleaved.rs`

| upstream test | C++ port |
| --- | --- |
| `interleaved_exchange_ignores_a_seven_second_responder_queue` | `tests/router/timesync_interleaved_test.cpp:TimesyncInterleaved.interleaved_exchange_ignores_a_seven_second_responder_queue` |
| `frames_keep_their_word_counts_and_flags` | `tests/router/timesync_interleaved_test.cpp:TimesyncInterleaved.frames_keep_their_word_counts_and_flags` |
| `quality_moves_from_unsynced_to_locked_and_holds_over` | `tests/router/timesync_interleaved_test.cpp:TimesyncInterleaved.quality_moves_from_unsynced_to_locked_and_holds_over` |
| `urgent_types_outrank_network_control_which_outranks_data` | `tests/router/timesync_interleaved_test.cpp:TimesyncInterleaved.urgent_types_outrank_network_control_which_outranks_data` |
| `utc_reports_ride_in_the_request_cookie_and_never_wrap` | `tests/router/timesync_interleaved_test.cpp:TimesyncInterleaved.utc_reports_ride_in_the_request_cookie_and_never_wrap` |

### `src/tests/timesync_nonce_e2e.rs`

| upstream test | C++ port |
| --- | --- |
| `sealed_packets_keep_their_full_nonce_and_time_sync_is_never_sealed` | `tests/router/timesync_nonce_e2e_test.cpp:TimesyncNonceE2e.sealed_packets_keep_their_full_nonce_and_time_sync_is_never_sealed` |
| `time_sync_nonces_do_not_repeat_within_their_cycle` | `tests/router/timesync_nonce_e2e_test.cpp:TimesyncNonceE2e.time_sync_nonces_do_not_repeat_within_their_cycle` |

### `src/tests/timesync_radio_sim.rs`

| upstream test | C++ port |
| --- | --- |
| `radio_sim_clean_link` | `tests/router/timesync_radio_sim_test.cpp:TimesyncRadioSim.radio_sim_clean_link` |
| `radio_sim_lossy_link` | `tests/router/timesync_radio_sim_test.cpp:TimesyncRadioSim.radio_sim_lossy_link` |
| `radio_sim_every_frame_waits` | `tests/router/timesync_radio_sim_test.cpp:TimesyncRadioSim.radio_sim_every_frame_waits` |
| `radio_sim_downstream_inherits_honest_bound_from_biased_rf` | `tests/router/timesync_radio_sim_test.cpp:TimesyncRadioSim.radio_sim_downstream_inherits_honest_bound_from_biased_rf` |
| `radio_sim_can_leg_stamp_error_stays_honest` | `tests/router/timesync_radio_sim_test.cpp:TimesyncRadioSim.radio_sim_can_leg_stamp_error_stays_honest` |
| `radio_sim_rf_t1_stamped_38ms_early_stays_honest` | `tests/router/timesync_radio_sim_test.cpp:TimesyncRadioSim.radio_sim_rf_t1_stamped_38ms_early_stays_honest` |
| `radio_sim_rf_t4_stamped_38ms_early_stays_honest` | `tests/router/timesync_radio_sim_test.cpp:TimesyncRadioSim.radio_sim_rf_t4_stamped_38ms_early_stays_honest` |
| `radio_sim_trace` (`#[ignore]`) | `tests/router/timesync_radio_sim_test.cpp:TimesyncRadioSim.DISABLED_radio_sim_trace` |
| `radio_sim_sweep` (`#[ignore]`) | `tests/router/timesync_radio_sim_test.cpp:TimesyncRadioSim.DISABLED_radio_sim_sweep` |
| `reading_timesync_status_does_not_change_the_trajectory` | `tests/router/timesync_radio_sim_test.cpp:TimesyncRadioSim.reading_timesync_status_does_not_change_the_trajectory` |
| `timesync_trajectory_probe` (`#[ignore]`) | `tests/router/timesync_radio_sim_test.cpp:TimesyncRadioSim.DISABLED_timesync_trajectory_probe` |
| `radio_sim_station_steps_hours_both_ways` | `tests/router/timesync_radio_sim_test.cpp:TimesyncRadioSim.radio_sim_station_steps_hours_both_ways` |
| `radio_sim_heavy_loss_bound_covers_error_while_acquiring` | `tests/router/timesync_radio_sim_test.cpp:TimesyncRadioSim.radio_sim_heavy_loss_bound_covers_error_while_acquiring` |
| `radio_sim_seeded_probe` (`#[ignore]`) | `tests/router/timesync_radio_sim_test.cpp:TimesyncRadioSim.DISABLED_radio_sim_seeded_probe` |
| `radio_sim_scenarios_hold_under_20_nonce_sequences` (`#[ignore]`) | `tests/router/timesync_radio_sim_test.cpp:TimesyncRadioSim.DISABLED_radio_sim_scenarios_hold_under_20_nonce_sequences` |

### `src/tests/timesync_step_epoch/sources_and_restarts.rs`

| upstream test | C++ port |
| --- | --- |
| `jumps_of_seconds_to_hours_from_operator_and_host_sources_converge` | `tests/router/timesync_step_epoch_sources_test.cpp:TimesyncStepEpoch.jumps_of_seconds_to_hours_from_operator_and_host_sources_converge` |
| `gps_source_jumps_and_station_authority_on_merge` | `tests/router/timesync_step_epoch_sources_test.cpp:TimesyncStepEpoch.gps_source_jumps_and_station_authority_on_merge` |
| `two_sources_have_a_deterministic_authority_and_hand_over_without_steps` | `tests/router/timesync_step_epoch_sources_test.cpp:TimesyncStepEpoch.two_sources_have_a_deterministic_authority_and_hand_over_without_steps` |
| `board_restart_and_late_joiner_adopt_the_network_epoch` | `tests/router/timesync_step_epoch_sources_test.cpp:TimesyncStepEpoch.board_restart_and_late_joiner_adopt_the_network_epoch` |
| `relay_hop_over_a_lossy_radio_follows_steps` | `tests/router/timesync_step_epoch_sources_test.cpp:TimesyncStepEpoch.relay_hop_over_a_lossy_radio_follows_steps` |
| `repeated_steps_settle_in_one_epoch_with_ordered_stamps` | `tests/router/timesync_step_epoch_sources_test.cpp:TimesyncStepEpoch.repeated_steps_settle_in_one_epoch_with_ordered_stamps` |
| `command_windows_hold_through_steps_during_an_active_sequence` | `tests/router/timesync_step_epoch_sources_test.cpp:TimesyncStepEpoch.command_windows_hold_through_steps_during_an_active_sequence` |
| `step_policy_inhibited_then_allowed_and_a_restarted_station_joins_in_flight` | `tests/router/timesync_step_epoch_sources_test.cpp:TimesyncStepEpoch.step_policy_inhibited_then_allowed_and_a_restarted_station_joins_in_flight` |
| `a_persisted_epoch_raises_the_network_after_a_whole_stack_restart` | `tests/router/timesync_step_epoch_sources_test.cpp:TimesyncStepEpoch.a_persisted_epoch_raises_the_network_after_a_whole_stack_restart` |
| `stamp_freshness_verdicts_and_identity_across_epochs` | `tests/router/timesync_step_epoch_sources_test.cpp:TimesyncStepEpoch.stamp_freshness_verdicts_and_identity_across_epochs` |
| `a_board_that_cannot_sync_judges_commands_from_heard_stamps` | `tests/router/timesync_step_epoch_sources_test.cpp:TimesyncStepEpoch.a_board_that_cannot_sync_judges_commands_from_heard_stamps` |
| `a_stated_epoch_zero_is_kept_and_an_unstated_one_is_filled_in` | `tests/router/timesync_step_epoch_sources_test.cpp:TimesyncStepEpoch.a_stated_epoch_zero_is_kept_and_an_unstated_one_is_filled_in` |
| `a_time_sync_response_fits_one_board_can_fragment_after_steps` | `tests/router/timesync_step_epoch_sources_test.cpp:TimesyncStepEpoch.a_time_sync_response_fits_one_board_can_fragment_after_steps` |

### `src/tests/timesync_step_epoch/steps_and_ordering.rs`

| upstream test | C++ port |
| --- | --- |
| `hours_long_station_steps_converge_network_wide_in_seconds` | `tests/router/timesync_step_epoch_steps_test.cpp:TimesyncStepEpoch.hours_long_station_steps_converge_network_wide_in_seconds` |
| `slew_below_the_step_threshold_step_above_and_inhibited_steps_slew` | `tests/router/timesync_step_epoch_steps_test.cpp:TimesyncStepEpoch.slew_below_the_step_threshold_step_above_and_inhibited_steps_slew` |
| `step_threshold_is_configurable` | `tests/router/timesync_step_epoch_steps_test.cpp:TimesyncStepEpoch.step_threshold_is_configurable` |
| `managed_state_orders_across_a_backward_step_and_refuses_pre_step_replays` | `tests/router/timesync_step_epoch_steps_test.cpp:TimesyncStepEpoch.managed_state_orders_across_a_backward_step_and_refuses_pre_step_replays` |
| `stamp_age_translates_across_remembered_steps` | `tests/router/timesync_step_epoch_steps_test.cpp:TimesyncStepEpoch.stamp_age_translates_across_remembered_steps` |
| `restarted_station_adopts_the_network_epoch` | `tests/router/timesync_step_epoch_steps_test.cpp:TimesyncStepEpoch.restarted_station_adopts_the_network_epoch` |
| `partitioned_steps_under_one_epoch_number_reconcile` | `tests/router/timesync_step_epoch_steps_test.cpp:TimesyncStepEpoch.partitioned_steps_under_one_epoch_number_reconcile` |
| `a_newer_epoch_on_any_packet_triggers_a_prompt_request` | `tests/router/timesync_step_epoch_steps_test.cpp:TimesyncStepEpoch.a_newer_epoch_on_any_packet_triggers_a_prompt_request` |

### `src/tests/topology_scratch_sharing_equivalence.rs`

| upstream test | C++ port |
| --- | --- |
| `lazy_views_clone_partial_and_nonfused_outer_end_keep_exact_ledger` | `tests/unit/topology_scratch_sharing_equivalence_test.cpp:TopologyScratchSharingEquivalence.LazyViewsClonePartialAndNonfusedOuterEndKeepExactLedger` |
| `actual_estimator_matches_former_results_and_every_lookup_across_bounded_random_catalogs` | `tests/unit/topology_scratch_sharing_equivalence_test.cpp:TopologyScratchSharingEquivalence.ActualEstimatorMatchesFormerResultsAndEveryLookupAcrossBoundedRandomCatalogs` |
| `typed_prior_queries_keep_same_short_circuit_and_provider_ledger` | `tests/unit/topology_scratch_sharing_equivalence_test.cpp:TopologyScratchSharingEquivalence.TypedPriorQueriesKeepSameShortCircuitAndProviderLedger` |
| `cursor_clones_never_own_or_early_drop_the_borrowed_provider` | `tests/unit/topology_scratch_sharing_equivalence_test.cpp:TopologyScratchSharingEquivalence.CursorClonesNeverOwnOrEarlyDropTheBorrowedProvider` |

### `src/tests/toside_inspection_metadata.rs`

| upstream test | C++ port |
| --- | --- |
| `toside_known_bulk_and_stop_keep_untracked_semantics` | `tests/router/tx_toside_inspection_metadata_test.cpp:TxTosideInspectionMetadata.TosideKnownBulkAndStopKeepUntrackedSemantics` |
| `toside_malformed_unknown_and_explicit_provenance_stay_conservative` | `tests/router/tx_toside_inspection_metadata_test.cpp:TxTosideInspectionMetadata.TosideMalformedUnknownAndExplicitProvenanceStayConservative` |
| `toside_reuse_has_zero_layout_growth_extra_field_has_a_cost` | not ported: compares Rust struct layouts (`size_of` of a test-local struct and a tuple) that the port does not record; it asserts nothing about router behaviour. |

### `src/tests/try_tx_queue_role_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `relay_role_refuses_application_origin_before_core_admission` | `tests/router/tx_try_tx_queue_role_test.cpp:TxTryTxQueueRole.RelayRoleRefusesApplicationOriginBeforeCoreAdmission` |

### `src/tests/unit_retry_sharing_equivalence.rs`

| upstream test | C++ port |
| --- | --- |
| `unit_retry_all_attempt_policies_and_error_owner_match_former_generic` | `tests/router/tx_unit_retry_sharing_equivalence_test.cpp:TxUnitRetrySharingEquivalence.UnitRetryAllAttemptPoliciesAndErrorOwnerMatchFormerGeneric` |
| `zero_attempts_preserves_original_panic_without_callback` | `tests/router/tx_unit_retry_sharing_equivalence_test.cpp:TxUnitRetrySharingEquivalenceDeathTest.ZeroAttemptsPreservesOriginalPanicWithoutCallback` |
| `owned_capture_drop_and_tail_early_return_timing_match_former` | `tests/router/tx_unit_retry_sharing_equivalence_test.cpp:TxUnitRetrySharingEquivalence.OwnedCaptureDropAndTailEarlyReturnTimingMatchFormer` |

### `src/tests/unroutable_backoff.rs`

| upstream test | C++ port |
| --- | --- |
| `unroutable_reliable_packets_cost_near_zero_dispatch_while_parked` | `tests/router/tx_unroutable_backoff_test.cpp:TxUnroutableBackoff.UnroutableReliablePacketsCostNearZeroDispatchWhileParked` |
| `parked_unroutable_packets_go_out_as_soon_as_a_route_appears` | `tests/router/tx_unroutable_backoff_test.cpp:TxUnroutableBackoff.ParkedUnroutablePacketsGoOutAsSoonAsARouteAppears` |
| `parked_unroutable_packets_still_expire_on_time` | `tests/router/tx_unroutable_backoff_test.cpp:TxUnroutableBackoff.ParkedUnroutablePacketsStillExpireOnTime` |
| `routable_traffic_flows_past_parked_unroutable_packets` | `tests/router/tx_unroutable_backoff_test.cpp:TxUnroutableBackoff.RoutableTrafficFlowsPastParkedUnroutablePackets` |
| `parked_packets_keep_priority_order_once_routable` | `tests/router/tx_unroutable_backoff_test.cpp:TxUnroutableBackoff.ParkedPacketsKeepPriorityOrderOnceRoutable` |
| `cached_discovery_route_charge_tracks_every_change` | `tests/router/tx_unroutable_backoff_test.cpp:TxUnroutableBackoff.CachedDiscoveryRouteChargeTracksEveryChange` |

### `src/tests/untemplated_transport.rs`

| upstream test | C++ port |
| --- | --- |
| `discovery_announcement_survives_receiver_restart_without_template_history` | `tests/router/sidefx_untemplated_transport_test.cpp:SidefxUntemplatedTransport.DiscoveryAnnouncementSurvivesReceiverRestartWithoutTemplateHistory`<br>`tests/router/sidefx_untemplated_transport_test.cpp:SidefxUntemplatedTransportRelay.DiscoveryAnnouncementSurvivesReceiverRestartWithoutTemplateHistory` |
| `zero_dictionary_keeps_canonical_bytes_and_rejects_bad_crc` | `tests/router/sidefx_untemplated_transport_test.cpp:SidefxUntemplatedTransport.ZeroDictionaryKeepsCanonicalBytesAndRejectsBadCrc`<br>`tests/router/sidefx_untemplated_transport_test.cpp:SidefxUntemplatedTransportRelay.ZeroDictionaryKeepsCanonicalBytesAndRejectsBadCrc` |
| `shared_bus_switches_to_canonical_frames_without_forgetting_rx_dictionary` | `tests/router/sidefx_untemplated_transport_test.cpp:SidefxUntemplatedTransport.SharedBusSwitchesToCanonicalFramesWithoutForgettingRxDictionary`<br>`tests/router/sidefx_untemplated_transport_test.cpp:SidefxUntemplatedTransportRelay.SharedBusSwitchesToCanonicalFramesWithoutForgettingRxDictionary` |

### `src/tests/zstd_frame_golden.rs`

| upstream test | C++ port |
| --- | --- |
| `level_one_frames_match_golden_digest_and_roundtrip` | `tests/unit/wire_format_test.cpp:ZstdFrameGolden.LevelOneFramesMatchGoldenDigestAndRoundtrip` |
| `linked_zstd_is_a_verified_release` | `tests/unit/wire_format_test.cpp:ZstdFrameGolden.LinkedZstdIsAVerifiedRelease` |
| `reference_zstd_1_5_7_frames_decode` | `tests/unit/wire_format_test.cpp:ZstdFrameGolden.ReferenceZstd157FramesDecode` |

### `src/timesync/calendar_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `calendar_roundtrips_era_and_year_boundaries` | `tests/unit/timesync_test.cpp:TimesyncCalendar.RoundtripsEraAndYearBoundaries` |
| `out_of_range_calendar_timestamps_are_rejected_without_wraparound` | `tests/unit/timesync_test.cpp:TimesyncCalendar.OutOfRangeCalendarTimestampsAreRejectedWithoutWraparound` |

### `src/timesync/fast_path_equivalence_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `small_divisor_division_is_exact` | `tests/unit/timesync_test.cpp:TimesyncFastPath.SmallDivisorDivisionIsExact` |
| `pow10_scaling_matches_mul_div_including_overflow_and_signs` | `tests/unit/timesync_test.cpp:TimesyncFastPath.Pow10ScalingMatchesMulDivIncludingOverflowAndSigns` |
| `calendar_conversions_match_the_128_bit_formulas` | `tests/unit/timesync_test.cpp:TimesyncFastPath.CalendarConversionsMatchThe128BitFormulas` |
| `slewed_clock_reads_match_the_reference_formula` | `tests/unit/timesync_test.cpp:TimesyncFastPath.SlewedClockReadsMatchTheReferenceFormula` |
| `source_clock_millisecond_read_matches_the_calendar_reading` | `tests/unit/timesync_test.cpp:TimesyncFastPath.SourceClockMillisecondReadMatchesTheCalendarReading` |

### `src/timesync/slew_absolute_target_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `remote_source_projection_survives_embedded_polling_and_source_updates` | `tests/router/timesync_slew_absolute_target_test.cpp:TimesyncSlewAbsoluteTarget.RemoteSourceProjectionSurvivesEmbeddedPollingAndSourceUpdates` |
| `repeated_absolute_target_does_not_accumulate_phase_error` | `tests/unit/timesync_test.cpp:TimesyncSlew.RepeatedAbsoluteTargetDoesNotAccumulatePhaseError` |
| `advancing_absolute_targets_converge_with_bounded_monotonic_slew` | `tests/unit/timesync_test.cpp:TimesyncSlew.AdvancingAbsoluteTargetsConvergeWithBoundedMonotonicSlew` |

### `src/timesync_discipline.rs`

| upstream test | C++ port |
| --- | --- |
| `symmetric_exchange_recovers_offset_exactly` | `tests/unit/timesync_discipline_test.cpp:TimesyncDiscipline.SymmetricExchangeRecoversOffsetExactly` |
| `long_responder_queue_does_not_bias_the_sample` | `tests/unit/timesync_discipline_test.cpp:TimesyncDiscipline.LongResponderQueueDoesNotBiasTheSample` |
| `rejects_impossible_and_overflowing_exchanges` | `tests/unit/timesync_discipline_test.cpp:TimesyncDiscipline.RejectsImpossibleAndOverflowingExchanges` |
| `learns_one_percent_hsi_and_holds_over_sixty_seconds` | `tests/unit/timesync_discipline_test.cpp:TimesyncDiscipline.LearnsOnePercentHsiAndHoldsOverSixtySeconds` |
| `popcorn_samples_are_rejected_until_the_path_really_changes` | `tests/unit/timesync_discipline_test.cpp:TimesyncDiscipline.PopcornSamplesAreRejectedUntilThePathReallyChanges` |
| `quality_flag_tracks_bound_with_hysteresis` | `tests/unit/timesync_discipline_test.cpp:TimesyncDiscipline.QualityFlagTracksBoundWithHysteresis` |
| `stamp_uncertainty_and_deficit_evidence_widen_the_bound` | `tests/unit/timesync_discipline_test.cpp:TimesyncDiscipline.StampUncertaintyAndDeficitEvidenceWidenTheBound` |
| `error_codes_round_up_and_saturate` | `tests/unit/timesync_discipline_test.cpp:TimesyncDiscipline.ErrorCodesRoundUpAndSaturate` |

### `src/type_stats.rs`

| upstream test | C++ port |
| --- | --- |
| `directional_size_and_full_width` | `tests/unit/type_stats_test.cpp:TypeStats.DirectionalSizeAndFullWidth` |
| `matches_full_model_for_mixed_retries_failures_and_saturation` | `tests/unit/type_stats_test.cpp:TypeStats.MatchesFullModelForMixedRetriesFailuresAndSaturation` |
| `directional_updates_do_not_allocate_and_promotion_is_reused` | `tests/unit/type_stats_test.cpp:TypeStats.DirectionalUpdatesDoNotAllocateAndPromotionIsReused` |
| `failure_before_first_packet_preserves_direction_and_totals` | `tests/unit/type_stats_test.cpp:TypeStats.FailureBeforeFirstPacketPreservesDirectionAndTotals` |

### `src/varint.rs`

| upstream test | C++ port |
| --- | --- |
| `scalar_ids_full_width_timestamps_and_bit_boundaries_roundtrip` | `tests/unit/varint_test.cpp:Varint.ScalarIdsFullWidthTimestampsAndBitBoundariesRoundtrip` |
| `truncated_and_overflowing_values_never_wrap_or_read_past_input` | `tests/unit/varint_test.cpp:Varint.TruncatedAndOverflowingValuesNeverWrapOrReadPastInput` |

### `src/wide_div.rs`

| upstream test | C++ port |
| --- | --- |
| `div_wide_matches_128_bit_division` | `tests/unit/wide_div_test.cpp:WideDiv.DivWideMatches128BitDivision` |

### `src/wire_bundle/lz_lite.rs`

| upstream test | C++ port |
| --- | --- |
| `round_trips` | `tests/unit/wire_bundle_test.cpp:LzLite.RoundTrips` |
| `rejects_malformed_without_panicking` | `tests/unit/wire_bundle_test.cpp:LzLite.RejectsMalformedWithoutPanicking` |
| `huge_lengths_are_refused_without_overflow` | `tests/unit/wire_bundle_test.cpp:LzLite.HugeLengthsAreRefusedWithoutOverflow` |

### `src/wire_format/bootstrap_compression_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `bootstrap_payloads_remain_decodable_without_optional_compression` | `tests/unit/wire_format_endpoint_decode_test.cpp:WireFormatBootstrapCompression.BootstrapPayloadsRemainDecodableWithoutOptionalCompression` |
| `ordinary_data_keeps_optional_payload_compression` | `tests/unit/wire_format_endpoint_decode_test.cpp:WireFormatBootstrapCompression.OrdinaryDataKeepsOptionalPayloadCompression` |

### `src/wire_format/endpoint_decode_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `time_epoch_round_trips_in_the_header` | `tests/unit/wire_format_endpoint_decode_test.cpp:WireFormatEndpointDecode.TimeEpochRoundTripsInTheHeader` |
| `numeric_sender_alias_keeps_packet_wire_and_receipt_identity` | `tests/unit/wire_format_endpoint_decode_test.cpp:WireFormatEndpointDecode.NumericSenderAliasKeepsPacketWireAndReceiptIdentity` |
| `scheduling_type_is_bounded_and_never_replaces_frame_validation` | `tests/unit/wire_format_endpoint_decode_test.cpp:WireFormatEndpointDecode.SchedulingTypeIsBoundedAndNeverReplacesFrameValidation` |
| `receipt_contract_omits_redundant_builtin_endpoints` | `tests/unit/wire_format_endpoint_decode_test.cpp:WireFormatEndpointDecode.ReceiptContractOmitsRedundantBuiltinEndpoints` |
| `borrowed_routing_header_preserves_targets_and_validates_truncated_contracts` | `tests/unit/wire_format_endpoint_decode_test.cpp:WireFormatEndpointDecode.BorrowedRoutingHeaderPreservesTargetsAndValidatesTruncatedContracts` |
| `large_packet_with_long_prefix_does_not_grow_packing_buffer` | `tests/unit/wire_format_endpoint_decode_test.cpp:WireFormatEndpointDecode.LargePacketWithLongPrefixDoesNotGrowPackingBuffer` |
| `endpoint_encodings_round_trip_and_reject_noncanonical_lists` | `tests/unit/wire_format_endpoint_decode_test.cpp:WireFormatEndpointDecode.EndpointEncodingsRoundTripAndRejectNoncanonicalLists` |

### `src/wire_format/envelope/envelope_memo_tests.rs`

| upstream test | C++ port |
| --- | --- |
| `memoized_envelopes_match_uncached_parses` | `tests/unit/wire_format_test.cpp:WireFormatEnvelopeMemo.MemoizedEnvelopesMatchUncachedParses` |
| `schema_changes_retire_memoized_envelopes` | `tests/unit/wire_format_test.cpp:WireFormatEnvelopeMemo.SchemaChangesRetireMemoizedEnvelopes` |

### `tests/accepted_queue_delivery.rs`

| upstream test | C++ port |
| --- | --- |
| `no_route_preserves_accepted_ordered_publications` | `tests/integration/accepted_queue_delivery_test.cpp:AcceptedQueueDelivery.NoRoutePreservesAcceptedOrderedPublications` |
| `post_handoff_failure_has_one_reliable_owner` | `tests/integration/accepted_queue_delivery_test.cpp:AcceptedQueueDelivery.PostHandoffFailureHasOneReliableOwner` |
| `unordered_post_handoff_failure_has_one_reliable_owner` | `tests/integration/accepted_queue_delivery_test.cpp:AcceptedQueueDelivery.UnorderedPostHandoffFailureHasOneReliableOwner` |
| `concurrent_publications_preserve_order_without_starving_other_types` | `tests/integration/accepted_queue_delivery_test.cpp:AcceptedQueueDelivery.ConcurrentPublicationsPreserveOrderWithoutStarvingOtherTypes` |
| `ordered_route_withdrawal_requires_a_real_destination_ack` | `tests/integration/accepted_queue_delivery_test.cpp:AcceptedQueueDelivery.OrderedRouteWithdrawalRequiresARealDestinationAck` |
| `unordered_route_withdrawal_requires_a_real_destination_ack` | `tests/integration/accepted_queue_delivery_test.cpp:AcceptedQueueDelivery.UnorderedRouteWithdrawalRequiresARealDestinationAck` |

### `tests/active_claim_queries_no_alloc.rs`

| upstream test | C++ port |
| --- | --- |
| `held_known_active_queries_allocate_and_pin_nothing` | `tests/alloc/active_claim_queries_no_alloc_test.cpp:ActiveClaimQueriesNoAlloc.HeldKnownActiveQueriesAllocateAndPinNothing` |

### `tests/c-system-test/c_system_test.rs`

| upstream test | C++ port |
| --- | --- |
| `run_c_system_test` | covered without a gtest: upstream's `c-system-test/` (byte-identical copy) builds against this library with `cmake -S c-system-test -B <dir> && cmake --build <dir> && ctest --test-dir <dir>`, running the same six C programs |

### `tests/compact_packet_no_alloc.rs`

| upstream test | C++ port |
| --- | --- |
| `store_pin_clone_read_compact_and_release_allocate_nothing` | `tests/alloc/compact_packet_no_alloc_test.cpp:CompactPacketNoAlloc.StorePinCloneReadCompactAndReleaseAllocateNothing` |
| `fixed_codec_and_chunk_scratch_never_allocate_after_startup` | `tests/alloc/compact_packet_no_alloc_test.cpp:CompactPacketNoAlloc.FixedCodecAndChunkScratchNeverAllocateAfterStartup` |

### `tests/compact_packet_store.rs`

| upstream test | C++ port |
| --- | --- |
| `compaction_preserves_pinned_and_shared_handles` | `tests/unit/packet_store_test.cpp:PacketStore.CompactionPreservesPinnedAndSharedHandles` |
| `large_buffers_are_barriers_and_exhaustion_does_not_corrupt` | `tests/unit/packet_store_test.cpp:PacketStore.LargeBuffersAreBarriersAndExhaustionDoesNotCorrupt` |
| `handle_table_and_ranges_are_bounded` | `tests/unit/packet_store_test.cpp:PacketStore.HandleTableAndRangesAreBounded` |
| `pins_survive_concurrent_compaction_and_default_replacement` | `tests/unit/packet_store_test.cpp:PacketStore.PinsSurviveConcurrentCompactionAndDefaultReplacement` |
| `compression_saves_total_bytes_and_decodes_only_intersecting_chunks` | `tests/unit/packet_store_test.cpp:PacketStoreCodec.CompressionSavesTotalBytesAndDecodesOnlyIntersectingChunks` |
| `codec_requires_an_explicit_workspace_budget` | `tests/unit/packet_store_test.cpp:PacketStoreCodec.CodecRequiresAnExplicitWorkspaceBudget` |
| `allocation_compacts_automatically_after_pins_are_released` | `tests/unit/packet_store_test.cpp:PacketStore.AllocationCompactsAutomaticallyAfterPinsAreReleased` |
| `randomized_reuse_compaction_and_pinning_preserve_every_live_payload` | `tests/unit/packet_store_test.cpp:PacketStore.RandomizedReuseCompactionAndPinningPreserveEveryLivePayload` |
| `consuming_packet_releases_original_payload_and_reads_a_field_without_a_cache` | `tests/unit/packet_store_test.cpp:PacketStoreCodec.ConsumingPacketReleasesOriginalPayloadAndReadsAFieldWithoutACache` |
| `shared_owners_use_one_arena_allocation` | `tests/unit/packet_store_test.cpp:PacketStore.SharedOwnersUseOneArenaAllocation` |
| `router_raw_queue_uses_arena_and_dispatches_after_default_replacement` | `tests/integration/compact_packet_store_test.cpp:PacketStore.RouterRawQueueUsesArenaAndDispatchesAfterDefaultReplacement` |
| `concurrent_shared_parking_coalesces_atomically` | `tests/unit/packet_store_test.cpp:PacketStore.ConcurrentSharedParkingCoalescesAtomically` |
| `bounded_codec_budget_and_chunk_scratch_cover_large_mixed_packets` | `tests/unit/packet_store_test.cpp:PacketStoreCodec.BoundedCodecBudgetAndChunkScratchCoverLargeMixedPackets` |
| `bounded_packet_conversion_releases_original_and_has_no_decode_cache` | `tests/unit/packet_store_test.cpp:PacketStoreCodec.BoundedPacketConversionReleasesOriginalAndHasNoDecodeCache` |
| `bounded_codec_pressure_soak` (`#[ignore]`) | `tests/integration/compact_packet_store_test.cpp:PacketStoreCodec.DISABLED_BoundedCodecPressureSoak` |

### `tests/compact_sender_address.rs`

| upstream test | C++ port |
| --- | --- |
| `public_function_preserves_literal_and_numeric_alias_contract` | `tests/alloc/compact_sender_address_test.cpp:CompactSenderAddress.PublicFunctionPreservesLiteralAndNumericAliasContract` |
| `public_identity_matches_actual_canonical_header_and_alias_packet_id` | `tests/alloc/compact_sender_address_test.cpp:CompactSenderAddress.PublicIdentityMatchesActualCanonicalHeaderAndAliasPacketId` |
| `compact_wire_identity_is_not_assigned_node_address_or_route_discovery` | `tests/alloc/compact_sender_address_test.cpp:CompactSenderAddress.CompactWireIdentityIsNotAssignedNodeAddressOrRouteDiscovery` |
| `pure_identity_allocates_nothing_for_names_aliases_and_malformed_text` | `tests/alloc/compact_sender_address_test.cpp:CompactSenderAddress.PureIdentityAllocatesNothingForNamesAliasesAndMalformedText` |
| `helper_does_not_populate_wire_cache_but_actual_pack_does` | `tests/alloc/compact_sender_address_test.cpp:CompactSenderAddress.HelperDoesNotPopulateWireCacheButActualPackDoes` |

### `tests/cross_binding_vectors.rs`

| upstream test | C++ port |
| --- | --- |
| `cross_binding_vectors` | `tests/unit/crypto_test.cpp:Crypto.CrossBindingVectors` |

### `tests/decoded_payload_memory.rs`

| upstream test | C++ port |
| --- | --- |
| `decoded_payload_is_refused_before_large_allocation_and_can_retry` | `tests/alloc/decoded_payload_memory_test.cpp:DecodedPayloadMemory.DecodedPayloadIsRefusedBeforeLargeAllocationAndCanRetry` |

### `tests/discovery_cache_pressure.rs`

| upstream test | C++ port |
| --- | --- |
| `router_rebuilds_full_baseline_after_releasing_obsolete_delta_copy` | `tests/alloc/discovery_cache_pressure_test.cpp:DiscoveryCachePressure.RouterRebuildsFullBaselineAfterReleasingObsoleteDeltaCopy` |
| `relay_rebuilds_full_baseline_after_releasing_obsolete_delta_copy` | `tests/alloc/discovery_cache_pressure_test.cpp:DiscoveryCachePressure.RelayRebuildsFullBaselineAfterReleasingObsoleteDeltaCopy` |

### `tests/discovery_clone_workspace.rs`

| upstream test | C++ port |
| --- | --- |
| `router_known_update_fits_and_preserves_other_peers` | `tests/alloc/discovery_clone_workspace_test.cpp:DiscoveryCloneWorkspace.RouterKnownUpdateFitsAndPreservesOtherPeers` |
| `relay_known_update_fits_and_preserves_other_peers` | `tests/alloc/discovery_clone_workspace_test.cpp:DiscoveryCloneWorkspace.RelayKnownUpdateFitsAndPreservesOtherPeers` |
| `router_declares_all_transaction_work` | `tests/alloc/discovery_clone_workspace_test.cpp:DiscoveryCloneWorkspace.RouterDeclaresAllTransactionWork` |
| `relay_declares_all_transaction_work` | `tests/alloc/discovery_clone_workspace_test.cpp:DiscoveryCloneWorkspace.RelayDeclaresAllTransactionWork` |
| `router_replaces_large_catalog_without_cloning_it` | `tests/alloc/discovery_clone_workspace_test.cpp:DiscoveryCloneWorkspace.RouterReplacesLargeCatalogWithoutCloningIt` |
| `relay_replaces_large_catalog_without_cloning_it` | `tests/alloc/discovery_clone_workspace_test.cpp:DiscoveryCloneWorkspace.RelayReplacesLargeCatalogWithoutCloningIt` |

### `tests/discovery_idle_memory.rs`

| upstream test | C++ port |
| --- | --- |
| `unchanged_discovery_polling_does_not_allocate_or_lose_routes` | `tests/alloc/discovery_idle_memory_test.cpp:DiscoveryIdleMemory.UnchangedDiscoveryPollingDoesNotAllocateOrLoseRoutes` |

### `tests/discovery_request_admission.rs`

| upstream test | C++ port |
| --- | --- |
| `empty_discovery_requests_reach_router_and_relay_under_control_only_headroom` | `tests/integration/discovery_request_admission_test.cpp:DiscoveryRequestAdmission.EmptyDiscoveryRequestsReachRouterAndRelayUnderControlOnlyHeadroom` |
| `nonempty_wrong_endpoint_and_corrupt_requests_cannot_use_control_reserve` | `tests/integration/discovery_request_admission_test.cpp:DiscoveryRequestAdmission.NonemptyWrongEndpointAndCorruptRequestsCannotUseControlReserve` |
| `legacy_probe_retains_full_ingress_estimate_for_discovery_requests` | `tests/integration/discovery_request_admission_test.cpp:DiscoveryRequestAdmission.LegacyProbeRetainsFullIngressEstimateForDiscoveryRequests` |

### `tests/embedded_cached_transit.rs`

| upstream test | C++ port |
| --- | --- |
| `no_std_router_and_relay_survive_dictionary_eviction_under_pressure` | `tests/integration/embedded_cached_transit_test.cpp:EmbeddedCachedTransit.NoStdRouterAndRelaySurviveDictionaryEvictionUnderPressure` |

### `tests/embedded_dynamic_schema.rs`

| upstream test | C++ port |
| --- | --- |
| `existing_firmware_learns_schema_additions_from_router_and_relay` | `tests/integration/embedded_dynamic_schema_test.cpp:EmbeddedDynamicSchema.ExistingFirmwareLearnsSchemaAdditionsFromRouterAndRelay` |

### `tests/embedded_lookup_cache.rs`

| upstream test | C++ port |
| --- | --- |
| `compiled_lookup_warmup_does_not_hide_overlay_metadata_updates` | `tests/integration/embedded_lookup_cache_test.cpp:EmbeddedLookupCache.CompiledLookupWarmupDoesNotHideOverlayMetadataUpdates` |

### `tests/embedded_schema_identity.rs`

| upstream test | C++ port |
| --- | --- |
| `compiled_catalog_and_runtime_parser_preserve_explicit_application_ids` | `tests/integration/embedded_schema_identity_test.cpp:EmbeddedSchemaIdentity.CompiledCatalogAndRuntimeParserPreserveExplicitApplicationIds`<br>`tests/unit/embedded_schema_catalog_test.cpp:EmbeddedSchemaCatalog.CompiledCatalogAndRuntimeParserPreserveExplicitApplicationIds` |
| `embedded_registration_and_merge_reject_reserved_ids_without_partial_mutation` | `tests/integration/embedded_schema_identity_test.cpp:EmbeddedSchemaIdentity.EmbeddedRegistrationAndMergeRejectReservedIdsWithoutPartialMutation` |

### `tests/embedded_schema_memory.rs`

| upstream test | C++ port |
| --- | --- |
| `embedded_schema_encodes_directly_into_one_large_allocation` | `tests/alloc/embedded_schema_memory_test.cpp:EmbeddedSchemaMemory.EmbeddedSchemaEncodesDirectlyIntoOneLargeAllocation` |
| `embedded_named_id_lookup_uses_retained_schema_storage` | `tests/alloc/embedded_schema_memory_test.cpp:EmbeddedSchemaMemory.EmbeddedNamedIdLookupUsesRetainedSchemaStorage` |
| `embedded_scheduling_metadata_follows_replaced_runtime_definitions` | `tests/alloc/embedded_schema_memory_test.cpp:EmbeddedSchemaMemory.EmbeddedSchedulingMetadataFollowsReplacedRuntimeDefinitions` |

### `tests/fair_admission.rs`

| upstream test | C++ port |
| --- | --- |
| `gateway_and_standalone_relay_reclaim_dominant_sender_before_refusing_valve_report` | `tests/alloc/fair_admission_test.cpp:FairAdmission.GatewayAndStandaloneRelayReclaimDominantSenderBeforeRefusingValveReport` |

### `tests/fragment_pressure_retry.rs`

| upstream test | C++ port |
| --- | --- |
| `router_retains_a_transfer_when_next_fragment_cannot_be_admitted` | `tests/integration/fragment_pressure_retry_test.cpp:FragmentPressureRetry.RouterRetainsATransferWhenNextFragmentCannotBeAdmitted` |
| `relay_retains_a_transfer_when_next_fragment_cannot_be_admitted` | `tests/integration/fragment_pressure_retry_test.cpp:FragmentPressureRetry.RelayRetainsATransferWhenNextFragmentCannotBeAdmitted` |

### `tests/frozen_proxy_reclaim.rs`

| upstream test | C++ port |
| --- | --- |
| `router_proxy_admits_captured_frozen_control_by_reclaiming_only_bulk` | `tests/integration/frozen_proxy_reclaim_test.cpp:FrozenProxyReclaim.RouterProxyAdmitsCapturedFrozenControlByReclaimingOnlyBulk` |
| `relay_proxy_admits_captured_frozen_control_by_reclaiming_only_bulk` | `tests/integration/frozen_proxy_reclaim_test.cpp:FrozenProxyReclaim.RelayProxyAdmitsCapturedFrozenControlByReclaimingOnlyBulk` |
| `router_arena_proxy_reclaims_payloads_for_captured_control` | `tests/integration/frozen_proxy_reclaim_test.cpp:FrozenProxyReclaim.RouterArenaProxyReclaimsPayloadsForCapturedControl` |
| `relay_arena_proxy_reclaims_payloads_for_captured_control` | `tests/integration/frozen_proxy_reclaim_test.cpp:FrozenProxyReclaim.RelayArenaProxyReclaimsPayloadsForCapturedControl` |
| `proxy_pressure_retry_within_replay_window_is_forwarded` | `tests/integration/frozen_proxy_reclaim_test.cpp:FrozenProxyReclaim.ProxyPressureRetryWithinReplayWindowIsForwarded` |

### `tests/frozen_shape_allocations.rs`

| upstream test | C++ port |
| --- | --- |
| `unknown_type_with_frozen_wire_shape_validates_without_fallback_allocations` | `tests/alloc/frozen_shape_allocations_test.cpp:FrozenShapeAllocations.UnknownTypeWithFrozenWireShapeValidatesWithoutFallbackAllocations` |

### `tests/frozen_target_packet.rs`

| upstream test | C++ port |
| --- | --- |
| `preparation_preserves_packet_identity_and_has_no_clock_or_queue_effect` | `tests/integration/frozen_target_packet_test.cpp:FrozenTargetPacket.PreparationPreservesPacketIdentityAndHasNoClockOrQueueEffect` |
| `refusals_retain_exact_original_and_never_fall_back_to_multicast` | `tests/integration/frozen_target_packet_test.cpp:FrozenTargetPacket.RefusalsRetainExactOriginalAndNeverFallBackToMulticast` |
| `identical_cohort_is_wire_idempotent_and_conflicting_cohorts_are_refused` | `tests/integration/frozen_target_packet_test.cpp:FrozenTargetPacket.IdenticalCohortIsWireIdempotentAndConflictingCohortsAreRefused` |
| `shared_endpoint_three_peers_retry_and_changed_discovery_keep_original_cohort` | `tests/integration/frozen_target_packet_test.cpp:FrozenTargetPacket.SharedEndpointThreePeersRetryAndChangedDiscoveryKeepOriginalCohort` |
| `address_book_metadata_is_actual_optional_identity_not_compact_source_alias` | `tests/integration/frozen_target_packet_test.cpp:FrozenTargetPacket.AddressBookMetadataIsActualOptionalIdentityNotCompactSourceAlias` |
| `actual_relay_preserves_frozen_contract_before_three_peer_local_handlers` | `tests/integration/frozen_target_packet_test.cpp:FrozenTargetPacket.ActualRelayPreservesFrozenContractBeforeThreePeerLocalHandlers` |

### `tests/generic_id_ranges.rs`

| upstream test | C++ port |
| --- | --- |
| `small_application_ids_and_endpoint_zero_keep_application_semantics` | `tests/integration/generic_id_ranges_test.cpp:GenericIdRanges.SmallApplicationIdsAndEndpointZeroKeepApplicationSemantics` |
| `later_schema_resolves_an_unclaimed_endpoint_placeholder` | `tests/integration/generic_id_ranges_test.cpp:GenericIdRanges.LaterSchemaResolvesAnUnclaimedEndpointPlaceholder` |

### `tests/generic_side_names.rs`

| upstream test | C++ port |
| --- | --- |
| `side_labels_do_not_select_codec_mtu_priority_or_routing` | `tests/integration/generic_side_names_test.cpp:GenericSideNames.SideLabelsDoNotSelectCodecMtuPriorityOrRouting` |

### `tests/lower_layer_packetization.rs`

| upstream test | C++ port |
| --- | --- |
| `aligned_chunks_reduce_physical_frames_without_reducing_logical_messages` | `tests/integration/lower_layer_packetization_test.cpp:LowerLayerPacketization.AlignedChunksReducePhysicalFramesWithoutReducingLogicalMessages` |

### `tests/managed_admission.rs`

| upstream test | C++ port |
| --- | --- |
| `low_schema_priority_managed_control_retains_bounded_reserved_admission` | `tests/integration/managed_admission_test.cpp:ManagedAdmission.LowSchemaPriorityManagedControlRetainsBoundedReservedAdmission` |

### `tests/managed_refresh_memory.rs`

| upstream test | C++ port |
| --- | --- |
| `repeated_variable_request_does_not_clone_learned_topology` | `tests/alloc/managed_refresh_memory_test.cpp:ManagedRefreshMemory.RepeatedVariableRequestDoesNotCloneLearnedTopology` |

### `tests/memory_pressure/admission_recovery.rs`

| upstream test | C++ port |
| --- | --- |
| `pressure_rejects_new_ingress_while_retained_work_dispatches_and_recovers` | `tests/alloc/memory_pressure/admission_recovery_test.cpp:MemoryPressureAdmissionRecovery.PressureRejectsNewIngressWhileRetainedWorkDispatchesAndRecovers` |
| `relay_drains_backpressured_frames_even_when_discovery_admission_is_refused` | `tests/alloc/memory_pressure/admission_recovery_test.cpp:MemoryPressureAdmissionRecovery.RelayDrainsBackpressuredFramesEvenWhenDiscoveryAdmissionIsRefused` |
| `full_arena_keeps_owned_heap_work_and_dispatch_recovers` | `tests/alloc/memory_pressure/admission_recovery_test.cpp:MemoryPressureAdmissionRecovery.FullArenaKeepsOwnedHeapWorkAndDispatchRecovers` |
| `live_return_route_survives_refused_ingress_but_invalid_or_wrong_side_does_not` | `tests/alloc/memory_pressure/admission_recovery_test.cpp:MemoryPressureAdmissionRecovery.LiveReturnRouteSurvivesRefusedIngressButInvalidOrWrongSideDoesNot` |
| `fragmented_queue_growth_returns_null_without_crashing_or_stopping_dispatch` | `tests/alloc/memory_pressure/admission_recovery_test.cpp:MemoryPressureAdmissionRecovery.FragmentedQueueGrowthReturnsNullWithoutCrashingOrStoppingDispatch` |

### `tests/memory_pressure/allocation_free_paths.rs`

| upstream test | C++ port |
| --- | --- |
| `idle_dispatch_with_learned_routes_does_not_allocate_destination_maps` | `tests/alloc/memory_pressure/allocation_free_paths_test.cpp:MemoryPressureAllocationFreePaths.IdleDispatchWithLearnedRoutesDoesNotAllocateDestinationMaps` |
| `small_wire_packets_do_not_allocate_temporary_contract_buffers` | `tests/alloc/memory_pressure/allocation_free_paths_test.cpp:MemoryPressureAllocationFreePaths.SmallWirePacketsDoNotAllocateTemporaryContractBuffers` |
| `frozen_receipt_wire_identity_does_not_allocate_metadata` | `tests/alloc/memory_pressure/allocation_free_paths_test.cpp:MemoryPressureAllocationFreePaths.FrozenReceiptWireIdentityDoesNotAllocateMetadata` |
| `wire_decode_reuses_owned_metadata_without_duplicate_allocations` | `tests/alloc/memory_pressure/allocation_free_paths_test.cpp:MemoryPressureAllocationFreePaths.WireDecodeReusesOwnedMetadataWithoutDuplicateAllocations` |
| `explicit_endpoint_bitmap_decodes_into_final_storage` | `tests/alloc/memory_pressure/allocation_free_paths_test.cpp:MemoryPressureAllocationFreePaths.ExplicitEndpointBitmapDecodesIntoFinalStorage` |
| `malformed_target_count_is_rejected_before_allocation` | `tests/alloc/memory_pressure/allocation_free_paths_test.cpp:MemoryPressureAllocationFreePaths.MalformedTargetCountIsRejectedBeforeAllocation` |
| `waiting_ordered_receipts_do_not_allocate_idle_maintenance_scratch` | `tests/alloc/memory_pressure/allocation_free_paths_test.cpp:MemoryPressureAllocationFreePaths.WaitingOrderedReceiptsDoNotAllocateIdleMaintenanceScratch` |
| `best_effort_telemetry_keeps_small_frames_and_does_not_fill_receipt_window` | `tests/alloc/memory_pressure/allocation_free_paths_test.cpp:MemoryPressureAllocationFreePaths.BestEffortTelemetryKeepsSmallFramesAndDoesNotFillReceiptWindow` |
| `known_peer_restart_does_not_require_a_full_discovery_snapshot_under_pressure` | `tests/alloc/memory_pressure/allocation_free_paths_test.cpp:MemoryPressureAllocationFreePaths.KnownPeerRestartDoesNotRequireAFullDiscoverySnapshotUnderPressure` |

### `tests/memory_pressure/cached_bridges.rs`

| upstream test | C++ port |
| --- | --- |
| `cached_bridge_forwards_in_small_fragments_without_admitting_cold_work` | `tests/alloc/memory_pressure/cached_bridges_test.cpp:MemoryPressureCachedBridges.CachedBridgeForwardsInSmallFragmentsWithoutAdmittingColdWork` |
| `standalone_relay_uses_cached_scratch_and_rechecks_expired_routes` | `tests/alloc/memory_pressure/cached_bridges_test.cpp:MemoryPressureCachedBridges.StandaloneRelayUsesCachedScratchAndRechecksExpiredRoutes` |
| `repeated_topology_merge_reuses_retained_nodes_without_scratch_allocations` | `tests/alloc/memory_pressure/cached_bridges_test.cpp:MemoryPressureCachedBridges.RepeatedTopologyMergeReusesRetainedNodesWithoutScratchAllocations` |
| `cached_two_and_three_endpoint_bridges_forward_without_general_scratch` | `tests/alloc/memory_pressure/cached_bridges_test.cpp:MemoryPressureCachedBridges.CachedTwoAndThreeEndpointBridgesForwardWithoutGeneralScratch` |

### `tests/memory_pressure/compact_and_snapshots.rs`

| upstream test | C++ port |
| --- | --- |
| `compact_cached_bridge_admits_only_reconstruction_before_cached_dispatch` | `tests/alloc/memory_pressure/compact_and_snapshots_test.cpp:MemoryPressureCompactAndSnapshots.CompactCachedBridgeAdmitsOnlyReconstructionBeforeCachedDispatch` |
| `compact_cached_relay_admits_only_reconstruction_before_cached_dispatch` | `tests/alloc/memory_pressure/compact_and_snapshots_test.cpp:MemoryPressureCompactAndSnapshots.CompactCachedRelayAdmitsOnlyReconstructionBeforeCachedDispatch` |
| `router_full_schema_snapshot_admits_learned_graph_before_allocating` | `tests/alloc/memory_pressure/compact_and_snapshots_test.cpp:MemoryPressureCompactAndSnapshots.RouterFullSchemaSnapshotAdmitsLearnedGraphBeforeAllocating` |
| `relay_full_schema_snapshot_admits_learned_graph_before_allocating` | `tests/alloc/memory_pressure/compact_and_snapshots_test.cpp:MemoryPressureCompactAndSnapshots.RelayFullSchemaSnapshotAdmitsLearnedGraphBeforeAllocating` |
| `compressed_opaque_transit_uses_bounded_admission_on_router_and_relay` | `tests/alloc/memory_pressure/compact_and_snapshots_test.cpp:MemoryPressureCompactAndSnapshots.CompressedOpaqueTransitUsesBoundedAdmissionOnRouterAndRelay` |

### `tests/memory_pressure/control_reclaim.rs`

| upstream test | C++ port |
| --- | --- |
| `router_status_ingress_reclaims_bulk_but_preserves_control` | `tests/alloc/memory_pressure/control_reclaim_test.cpp:MemoryPressureControlReclaim.RouterStatusIngressReclaimsBulkButPreservesControl` |
| `relay_status_ingress_reclaims_bulk_but_preserves_control` | `tests/alloc/memory_pressure/control_reclaim_test.cpp:MemoryPressureControlReclaim.RelayStatusIngressReclaimsBulkButPreservesControl` |
| `managed_subscription_request_avoids_full_schema_scratch` | `tests/alloc/memory_pressure/control_reclaim_test.cpp:MemoryPressureControlReclaim.ManagedSubscriptionRequestAvoidsFullSchemaScratch` |
| `relay_forwards_subscription_request_without_schema_scratch` | `tests/alloc/memory_pressure/control_reclaim_test.cpp:MemoryPressureControlReclaim.RelayForwardsSubscriptionRequestWithoutSchemaScratch` |
| `topology_summary_does_not_copy_repeated_sources_or_endpoints` | `tests/alloc/memory_pressure/control_reclaim_test.cpp:MemoryPressureControlReclaim.TopologySummaryDoesNotCopyRepeatedSourcesOrEndpoints` |
| `topology_updates_move_new_nodes_and_do_not_clone_retained_graphs` | `tests/alloc/memory_pressure/control_reclaim_test.cpp:MemoryPressureControlReclaim.TopologyUpdatesMoveNewNodesAndDoNotCloneRetainedGraphs` |

### `tests/memory_pressure/fragments_and_transit.rs`

| upstream test | C++ port |
| --- | --- |
| `fragment_pressure_reclaims_bulk_and_accepts_duplicate_without_new_allocation` | `tests/alloc/memory_pressure/fragments_and_transit_test.cpp:MemoryPressureFragmentsAndTransit.FragmentPressureReclaimsBulkAndAcceptsDuplicateWithoutNewAllocation` |
| `warmed_relay_transit_dispatch_has_a_bounded_allocation_budget` | `tests/alloc/memory_pressure/fragments_and_transit_test.cpp:MemoryPressureFragmentsAndTransit.WarmedRelayTransitDispatchHasABoundedAllocationBudget` |
| `fragmented_known_topology_recovers_without_two_full_working_copies` | `tests/alloc/memory_pressure/fragments_and_transit_test.cpp:MemoryPressureFragmentsAndTransit.FragmentedKnownTopologyRecoversWithoutTwoFullWorkingCopies` |
| `c_metadata_queries_do_not_clone_owned_type_definitions` | `tests/alloc/memory_pressure/fragments_and_transit_test.cpp:MemoryPressureFragmentsAndTransit.CMetadataQueriesDoNotCloneOwnedTypeDefinitions` |
| `duplicate_fragment_retries_cannot_keep_stalled_transfers_alive` | `tests/alloc/memory_pressure/fragments_and_transit_test.cpp:MemoryPressureFragmentsAndTransit.DuplicateFragmentRetriesCannotKeepStalledTransfersAlive` |
| `unchanged_address_liveness_inspection_does_not_allocate_under_pressure` | `tests/alloc/memory_pressure/fragments_and_transit_test.cpp:MemoryPressureFragmentsAndTransit.UnchangedAddressLivenessInspectionDoesNotAllocateUnderPressure` |
| `transparent_relay_forwards_repeated_addresses_for_global_collision_arbitration` | `tests/alloc/memory_pressure/fragments_and_transit_test.cpp:MemoryPressureFragmentsAndTransit.TransparentRelayForwardsRepeatedAddressesForGlobalCollisionArbitration` |

### `tests/memory_pressure/metadata_and_scheduling.rs`

| upstream test | C++ port |
| --- | --- |
| `retained_fragment_insertion_does_not_charge_complete_packet_decoder` | `tests/alloc/memory_pressure/metadata_and_scheduling_test.cpp:MemoryPressureMetadataAndScheduling.RetainedFragmentInsertionDoesNotChargeCompletePacketDecoder` |
| `scheduling_metadata_queries_do_not_allocate_for_known_or_unknown_types` | `tests/alloc/memory_pressure/metadata_and_scheduling_test.cpp:MemoryPressureMetadataAndScheduling.SchedulingMetadataQueriesDoNotAllocateForKnownOrUnknownTypes` |
| `full_topology_response_has_bounded_snapshot_allocation_peak` | `tests/alloc/memory_pressure/metadata_and_scheduling_test.cpp:MemoryPressureMetadataAndScheduling.FullTopologyResponseHasBoundedSnapshotAllocationPeak` |
| `codec_metadata_yields_before_physical_route_scratch_admission` | `tests/alloc/memory_pressure/metadata_and_scheduling_test.cpp:MemoryPressureMetadataAndScheduling.CodecMetadataYieldsBeforePhysicalRouteScratchAdmission` |

### `tests/memory_pressure/reserved_control.rs`

| upstream test | C++ port |
| --- | --- |
| `bounded_reliable_control_uses_reserved_admission_in_router_and_relay` | `tests/alloc/memory_pressure/reserved_control_test.cpp:MemoryPressureReservedControl.BoundedReliableControlUsesReservedAdmissionInRouterAndRelay` |
| `topology_encoding_does_not_clone_normalized_graph_strings` | `tests/alloc/memory_pressure/reserved_control_test.cpp:MemoryPressureReservedControl.TopologyEncodingDoesNotCloneNormalizedGraphStrings` |
| `memory_counters_are_allocation_free_even_when_admission_refuses_work` | `tests/alloc/memory_pressure/reserved_control_test.cpp:MemoryPressureReservedControl.MemoryCountersAreAllocationFreeEvenWhenAdmissionRefusesWork` |
| `sparse_router_and_relay_side_metadata_avoids_large_btree_leaf_allocations` | `tests/alloc/memory_pressure/reserved_control_test.cpp:MemoryPressureReservedControl.SparseRouterAndRelaySideMetadataAvoidsLargeBtreeLeafAllocations` |
| `sparse_managed_cache_avoids_large_leaf_and_reuses_entry_on_updates` | `tests/alloc/memory_pressure/reserved_control_test.cpp:MemoryPressureReservedControl.SparseManagedCacheAvoidsLargeLeafAndReusesEntryOnUpdates` |
| `duplicate_topology_refresh_fits_small_headroom_on_router_and_relay` | `tests/alloc/memory_pressure/reserved_control_test.cpp:MemoryPressureReservedControl.DuplicateTopologyRefreshFitsSmallHeadroomOnRouterAndRelay` |
| `unchanged_unsequenced_topology_wire_needs_no_allocations_or_queue_headroom` | `tests/alloc/memory_pressure/reserved_control_test.cpp:MemoryPressureReservedControl.UnchangedUnsequencedTopologyWireNeedsNoAllocationsOrQueueHeadroom` |

### `tests/memory_pressure/topology_recovery.rs`

| upstream test | C++ port |
| --- | --- |
| `topology_request_recovers_named_baseline_without_schema_scratch` | `tests/alloc/memory_pressure/topology_recovery_test.cpp:MemoryPressureTopologyRecovery.TopologyRequestRecoversNamedBaselineWithoutSchemaScratch` |
| `topology_recovery_without_preferred_master_uses_phase_peak` | `tests/alloc/memory_pressure/topology_recovery_test.cpp:MemoryPressureTopologyRecovery.TopologyRecoveryWithoutPreferredMasterUsesPhasePeak` |
| `topology_recovery_with_overlapping_peer_views_uses_unique_union` | `tests/alloc/memory_pressure/topology_recovery_test.cpp:MemoryPressureTopologyRecovery.TopologyRecoveryWithOverlappingPeerViewsUsesUniqueUnion` |
| `relay_topology_request_recovers_named_baseline_without_schema_scratch` | `tests/alloc/memory_pressure/topology_recovery_test.cpp:MemoryPressureTopologyRecovery.RelayTopologyRequestRecoversNamedBaselineWithoutSchemaScratch` |
| `named_id_lookup_does_not_clone_schema_definitions` | `tests/alloc/memory_pressure/topology_recovery_test.cpp:MemoryPressureTopologyRecovery.NamedIdLookupDoesNotCloneSchemaDefinitions` |

### `tests/network_variable_cache_invalidation.rs`

| upstream test | C++ port |
| --- | --- |
| `selective_retirement_keeps_other_values_permissions_and_callback` | `tests/alloc/network_variable_cache_invalidation_test.cpp:NetworkVariableCacheInvalidation.SelectiveRetirementKeepsOtherValuesPermissionsAndCallback` |
| `clear_all_retires_every_observation_but_keeps_both_registrations` | `tests/alloc/network_variable_cache_invalidation_test.cpp:NetworkVariableCacheInvalidation.ClearAllRetiresEveryObservationButKeepsBothRegistrations` |
| `rejected_packed_value_can_reach_the_same_callback_again_without_rebinding` | `tests/alloc/network_variable_cache_invalidation_test.cpp:NetworkVariableCacheInvalidation.RejectedPackedValueCanReachTheSameCallbackAgainWithoutRebinding` |
| `actual_discovery_advertisements_keep_invalidated_variables_registered` | `tests/alloc/network_variable_cache_invalidation_test.cpp:NetworkVariableCacheInvalidation.ActualDiscoveryAdvertisementsKeepInvalidatedVariablesRegistered` |

### `tests/p2p_stream_radio_overhead.rs`

| upstream test | C++ port |
| --- | --- |
| `bulk_p2p_stream_bytes_on_air` | `tests/integration/p2p_stream_radio_overhead_test.cpp:P2pStreamRadioOverhead.BulkP2pStreamBytesOnAir` |

### `tests/packet_identity.rs`

| upstream test | C++ port |
| --- | --- |
| `captured_mcu_startup_warning_keeps_canonical_receipt_identity` | `tests/unit/packet_identity_test.cpp:PacketIdentity.CapturedMcuStartupWarningKeepsCanonicalReceiptIdentity` |
| `endpoint_order_and_duplicates_do_not_change_wire_receipt_identity` | `tests/unit/packet_identity_test.cpp:PacketIdentity.EndpointOrderAndDuplicatesDoNotChangeWireReceiptIdentity` |

### `tests/packet_packing_memory.rs`

| upstream test | C++ port |
| --- | --- |
| `schema_packing_allocates_only_one_frame_sized_buffer` | `tests/alloc/packet_packing_memory_test.cpp:PacketPackingMemory.SchemaPackingAllocatesOnlyOneFrameSizedBuffer` |
| `schema_chunks_do_not_allocate_body_and_wrapper_copies` | `tests/alloc/packet_packing_memory_test.cpp:PacketPackingMemory.SchemaChunksDoNotAllocateBodyAndWrapperCopies` |
| `incompressible_user_payload_packing_allocates_only_one_frame_sized_buffer` | `tests/alloc/packet_packing_memory_test.cpp:PacketPackingMemory.IncompressibleUserPayloadPackingAllocatesOnlyOneFrameSizedBuffer` |
| `incompressible_user_payload_chunks_do_not_allocate_body_and_wrapper_copies` | `tests/alloc/packet_packing_memory_test.cpp:PacketPackingMemory.IncompressibleUserPayloadChunksDoNotAllocateBodyAndWrapperCopies` |

### `tests/packet_routing_memory.rs`

| upstream test | C++ port |
| --- | --- |
| `packed_best_effort_forwarding_has_bounded_allocation_work` | `tests/alloc/packet_routing_memory_test.cpp:PacketRoutingMemory.PackedBestEffortForwardingHasBoundedAllocationWork` |
| `large_transit_payload_is_not_decoded_by_ack_route_checks` | `tests/alloc/packet_routing_memory_test.cpp:PacketRoutingMemory.LargeTransitPayloadIsNotDecodedByAckRouteChecks` |
| `packed_transit_selects_weighted_route_once_per_packet` | `tests/alloc/packet_routing_memory_test.cpp:PacketRoutingMemory.PackedTransitSelectsWeightedRouteOncePerPacket` |
| `two_and_three_endpoint_packed_forwarding_have_bounded_allocation_work` | `tests/alloc/packet_routing_memory_test.cpp:PacketRoutingMemory.TwoAndThreeEndpointPackedForwardingHaveBoundedAllocationWork` |

### `tests/payload_codec_process.rs`

| upstream test | C++ port |
| --- | --- |
| `isolated_router_codec_node` (`#[ignore]`) | `tests/integration/payload_codec_process_test.cpp:PayloadCodecProcess.DISABLED_IsolatedRouterCodecNode` |

### `tests/peer_clock_allocation.rs`

| upstream test | C++ port |
| --- | --- |
| `null_record_or_key_allocation_keeps_old_clock_and_releases_staging` | `tests/alloc/peer_clock_allocation_test.cpp:PeerClockAllocation.NullRecordOrKeyAllocationKeepsOldClockAndReleasesStaging` |
| `known_clock_source_refresh_needs_no_record_or_key_allocation` | `tests/alloc/peer_clock_allocation_test.cpp:PeerClockAllocation.KnownClockSourceRefreshNeedsNoRecordOrKeyAllocation` |

### `tests/peer_tracker_refresh.rs`

| upstream test | C++ port |
| --- | --- |
| `tracker_refresh_reuses_the_peer_record` | `tests/alloc/peer_tracker_refresh_test.cpp:PeerTrackerRefresh.TrackerRefreshReusesThePeerRecord` |
| `thirty_two_peer_sources_fit_small_contiguous_blocks_and_keep_all_sources` | `tests/alloc/peer_tracker_refresh_test.cpp:PeerTrackerRefresh.ThirtyTwoPeerSourcesFitSmallContiguousBlocksAndKeepAllSources` |

### `tests/pending_snapshot.rs`

| upstream test | C++ port |
| --- | --- |
| `pending_snapshot_is_paginated_without_allocating_or_mutating_delivery` | `tests/alloc/pending_snapshot_test.cpp:PendingSnapshot.PendingSnapshotIsPaginatedWithoutAllocatingOrMutatingDelivery` |

### `tests/pending_type_no_alloc.rs`

| upstream test | C++ port |
| --- | --- |
| `known_packed_pending_type_queries_allocate_and_pin_nothing` | `tests/alloc/pending_type_no_alloc_test.cpp:PendingTypeNoAlloc.KnownPackedPendingTypeQueriesAllocateAndPinNothing` |

### `tests/queue_deadline.rs`

| upstream test | C++ port |
| --- | --- |
| `one_millisecond_budget_services_multiple_packets_and_stops_at_deadline` | `tests/integration/queue_deadline_test.cpp:QueueDeadline.OneMillisecondBudgetServicesMultiplePacketsAndStopsAtDeadline` |

### `tests/radio_receipt_loss.rs`

| upstream test | C++ port |
| --- | --- |
| `one_lost_radio_receipt_recovers_inside_the_configured_retry_window` | `tests/integration/radio_receipt_loss_test.cpp:RadioReceiptLoss.OneLostRadioReceiptRecoversInsideTheConfiguredRetryWindow` |

### `tests/radio_startup_receipt.rs`

| upstream test | C++ port |
| --- | --- |
| `captured_radio_startup_receipt_survives_bounded_retry_tuning` | `tests/integration/radio_startup_receipt_test.cpp:RadioStartupReceipt.CapturedRadioStartupReceiptSurvivesBoundedRetryTuning` |

### `tests/relay_wire_compatibility.rs`

| upstream test | C++ port |
| --- | --- |
| `public_relay_preserves_legacy_wire_and_canonical_identity` | `tests/router/p2p_relay_wire_compatibility_test.cpp:P2pRelayWireCompatibility.PublicRelayPreservesLegacyWireAndCanonicalIdentity` |

### `tests/reliable_tracking_fragmentation.rs`

| upstream test | C++ port |
| --- | --- |
| `reliable_tracking_fits_fragmented_heap_and_preserves_pending_owner` | `tests/alloc/reliable_tracking_fragmentation_test.cpp:ReliableTrackingFragmentation.ReliableTrackingFitsFragmentedHeapAndPreservesPendingOwner` |

### `tests/runtime_schema_cohesion.rs`

| upstream test | C++ port |
| --- | --- |
| `runtime_declarations_and_complementary_catalogs_form_one_routable_schema` | `tests/integration/runtime_schema_cohesion_test.cpp:RuntimeSchemaCohesion.RuntimeDeclarationsAndComplementaryCatalogsFormOneRoutableSchema` |

### `tests/runtime_schema_process.rs`

| upstream test | C++ port |
| --- | --- |
| `isolated_schema_node` (`#[ignore]`) | `tests/integration/runtime_schema_process_test.cpp:RuntimeSchemaProcess.DISABLED_IsolatedSchemaNode` |

### `tests/rust-system-test/compression_memory_pool_test.rs`

| upstream test | C++ port |
| --- | --- |
| `compression_path_is_stable_under_limited_memory_pool` | `tests/alloc/compression_memory_pool_test.cpp:CompressionMemoryPoolTest.CompressionPathIsStableUnderLimitedMemoryPool` |

### `tests/rust-system-test/embedded_memory_behavior_test.rs`

| upstream test | C++ port |
| --- | --- |
| `embedded_router_merges_remote_schema_into_its_bounded_overlay` | `tests/integration/system_embedded_memory_behavior_test.cpp:SystemEmbeddedMemoryBehavior.EmbeddedRouterMergesRemoteSchemaIntoItsBoundedOverlay` |
| `embedded_router_charges_only_the_retained_schema_delta` | `tests/integration/system_embedded_memory_behavior_test.cpp:SystemEmbeddedMemoryBehavior.EmbeddedRouterChargesOnlyTheRetainedSchemaDelta` |
| `embedded_router_advertises_its_merged_schema` | `tests/integration/system_embedded_memory_behavior_test.cpp:SystemEmbeddedMemoryBehavior.EmbeddedRouterAdvertisesItsMergedSchema` |
| `embedded_schema_budget_failure_is_atomic` | `tests/integration/system_embedded_memory_behavior_test.cpp:SystemEmbeddedMemoryBehavior.EmbeddedSchemaBudgetFailureIsAtomic` |
| `identical_new_wire_rows_publish_and_charge_each_identity_once` | `tests/integration/system_embedded_memory_behavior_test.cpp:SystemEmbeddedMemoryBehavior.IdenticalNewWireRowsPublishAndChargeEachIdentityOnce` |

### `tests/rust-system-test/full_system_test.rs`

| upstream test | C++ port |
| --- | --- |
| `multibus_relay_and_router_relay_mode_both_endpoints_exercised` | `tests/integration/system_full_system_test.cpp:SystemFullSystem.MultibusRelayAndRouterRelayModeBothEndpointsExercised` |

### `tests/rust-system-test/memory_lifecycle_test.rs`

| upstream test | C++ port |
| --- | --- |
| `repeated_runtime_churn_returns_all_temporary_allocations` | `tests/alloc/memory_lifecycle_test.cpp:MemoryLifecycleTest.RepeatedRuntimeChurnReturnsAllTemporaryAllocations` |

### `tests/rust-system-test/reliable_drop_tests/churn_soak.rs`

| upstream test | C++ port |
| --- | --- |
| `comprehensive_multinode_churn_soak_exercises_stack_features` (`#[ignore]`) | `tests/integration/system_reliable_drop_churn_soak_test.cpp:SystemReliableDropChurnSoak.DISABLED_ComprehensiveMultinodeChurnSoakExercisesStackFeatures` |

### `tests/rust-system-test/reliable_drop_tests/end_to_end.rs`

| upstream test | C++ port |
| --- | --- |
| `end_to_end_reliable_ack_routes_back_without_flooding` | `tests/integration/system_reliable_drop_end_to_end_test.cpp:SystemReliableDropEndToEnd.EndToEndReliableAckRoutesBackWithoutFlooding` |
| `end_to_end_reliable_waits_for_all_discovered_holders` | `tests/integration/system_reliable_drop_end_to_end_test.cpp:SystemReliableDropEndToEnd.EndToEndReliableWaitsForAllDiscoveredHolders` |

### `tests/rust-system-test/reliable_drop_tests/link_recovery.rs`

| upstream test | C++ port |
| --- | --- |
| `reliable_link_recovers_from_dropped_frames` | `tests/integration/system_reliable_drop_link_recovery_test.cpp:SystemReliableDropLinkRecovery.ReliableLinkRecoversFromDroppedFrames` |
| `reliable_ordered_delivers_in_order` | `tests/integration/system_reliable_drop_link_recovery_test.cpp:SystemReliableDropLinkRecovery.ReliableOrderedDeliversInOrder` |
| `ordered_end_to_end_waits_for_ack_across_unsequenced_gateway` | `tests/integration/system_reliable_drop_link_recovery_test.cpp:SystemReliableDropLinkRecovery.OrderedEndToEndWaitsForAckAcrossUnsequencedGateway` |
| `unordered_pressure_batches_recover_lost_data_and_receipt_without_duplicates` | `tests/integration/system_reliable_drop_link_recovery_test.cpp:SystemReliableDropLinkRecovery.UnorderedPressureBatchesRecoverLostDataAndReceiptWithoutDuplicates` |
| `pressure_sd_busy_handler_withholds_receipt_until_atomic_handoff_succeeds` | `tests/integration/system_reliable_drop_link_recovery_test.cpp:SystemReliableDropLinkRecovery.PressureSdBusyHandlerWithholdsReceiptUntilAtomicHandoffSucceeds` |

### `tests/rust-system-test/reliable_drop_tests/multidrop_forwarding.rs`

| upstream test | C++ port |
| --- | --- |
| `reliable_multidrop_forwarding_disables_hop_reliable_on_shared_side` | `tests/integration/system_reliable_drop_multidrop_forwarding_test.cpp:SystemReliableDropMultidropForwarding.ReliableMultidropForwardingDisablesHopReliableOnSharedSide` |
| `mixed_first_hop_reliable_modes_still_reach_final_node` | `tests/integration/system_reliable_drop_multidrop_forwarding_test.cpp:SystemReliableDropMultidropForwarding.MixedFirstHopReliableModesStillReachFinalNode` |
| `delayed_intermediate_rx_processing_only_delays_reliable_delivery` | `tests/integration/system_reliable_drop_multidrop_forwarding_test.cpp:SystemReliableDropMultidropForwarding.DelayedIntermediateRxProcessingOnlyDelaysReliableDelivery` |
| `reflected_duplicate_ordered_frames_do_not_confuse_final_receiver` | `tests/integration/system_reliable_drop_multidrop_forwarding_test.cpp:SystemReliableDropMultidropForwarding.ReflectedDuplicateOrderedFramesDoNotConfuseFinalReceiver` |

### `tests/rust-system-test/reliable_drop_tests/rocket_topology.rs`

| upstream test | C++ port |
| --- | --- |
| `reliable_rocket_topology_exports_missing_boards_and_reaches_actuator` | `tests/integration/system_reliable_drop_rocket_topology_test.cpp:SystemReliableDropRocketTopology.ReliableRocketTopologyExportsMissingBoardsAndReachesActuator` |
| `reliable_multidrop_rocket_bus_reaches_actuator_and_exports_full_topology` | `tests/integration/system_reliable_drop_rocket_topology_test.cpp:SystemReliableDropRocketTopology.ReliableMultidropRocketBusReachesActuatorAndExportsFullTopology` |
| `reliable_multidrop_bus_retries_until_missed_listener_receives_frame` | `tests/integration/system_reliable_drop_rocket_topology_test.cpp:SystemReliableDropRocketTopology.ReliableMultidropBusRetriesUntilMissedListenerReceivesFrame` |

### `tests/rust-system-test/reliable_drop_tests/soak_harness.rs`

| upstream test | C++ port |
| --- | --- |
| `template_enabled_ordered_stream_uses_self_describing_headers` | `tests/integration/system_reliable_drop_soak_harness_test.cpp:SystemReliableDropSoakHarness.TemplateEnabledOrderedStreamUsesSelfDescribingHeaders` |

### `tests/rust-system-test/rust_system_test.rs`

| upstream test | C++ port |
| --- | --- |
| `router_runtime_route_modes_work_in_system_flow` | `tests/integration/system_rust_system_test.cpp:SystemRustSystem.RouterRuntimeRouteModesWorkInSystemFlow` |
| `relay_runtime_route_modes_work_in_system_flow` | `tests/integration/system_rust_system_test.cpp:SystemRustSystem.RelayRuntimeRouteModesWorkInSystemFlow` |
| `threaded_system_sim_rust` | `tests/integration/system_rust_system_test.cpp:SystemRustSystem.ThreadedSystemSimRust` |

### `tests/rust-system-test/single_threaded_test.rs`

| upstream test | C++ port |
| --- | --- |
| `single_threaded_router_stress` | `tests/integration/system_single_threaded_test.cpp:SystemSingleThreaded.SingleThreadedRouterStress` |

### `tests/rust-system-test/timesync_system_test.rs`

| upstream test | C++ port |
| --- | --- |
| `timesync_offset_delay_and_timestamp_update` | `tests/integration/system_timesync_system_test.cpp:SystemTimesyncSystem.TimesyncOffsetDelayAndTimestampUpdate` |
| `timesync_failover_selects_next_source` | `tests/integration/system_timesync_system_test.cpp:SystemTimesyncSystem.TimesyncFailoverSelectsNextSource` |
| `vehicle_priority_prefers_rf_then_groundstation_then_default_promotion` | `tests/integration/system_timesync_system_test.cpp:SystemTimesyncSystem.VehiclePriorityPrefersRfThenGroundstationThenDefaultPromotion` |
| `timesync_equal_priority_failover_uses_standby_without_reannounce` | `tests/integration/system_timesync_system_test.cpp:SystemTimesyncSystem.TimesyncEqualPriorityFailoverUsesStandbyWithoutReannounce` |
| `source_role_participates_in_priority_election_and_follows_better_remote` | `tests/integration/system_timesync_system_test.cpp:SystemTimesyncSystem.SourceRoleParticipatesInPriorityElectionAndFollowsBetterRemote` |
| `same_priority_leader_gets_boosted_priority` | `tests/integration/system_timesync_system_test.cpp:SystemTimesyncSystem.SamePriorityLeaderGetsBoostedPriority` |
| `consumer_can_promote_when_no_remote_producer_and_has_time` | `tests/integration/system_timesync_system_test.cpp:SystemTimesyncSystem.ConsumerCanPromoteWhenNoRemoteProducerAndHasTime` |
| `consumer_promotion_can_be_disabled` | `tests/integration/system_timesync_system_test.cpp:SystemTimesyncSystem.ConsumerPromotionCanBeDisabled` |
| `router_internal_timesync_endpoint_updates_network_time` | `tests/integration/system_timesync_system_test.cpp:SystemTimesyncSystem.RouterInternalTimesyncEndpointUpdatesNetworkTime` |
| `remote_clock_projection_is_independent_of_poll_and_read_cadence` | `tests/integration/system_timesync_system_test.cpp:SystemTimesyncSystem.RemoteClockProjectionIsIndependentOfPollAndReadCadence` |
| `router_failover_slews_without_jumping_backwards` | `tests/integration/system_timesync_system_test.cpp:SystemTimesyncSystem.RouterFailoverSlewsWithoutJumpingBackwards` |
| `router_clears_stale_pending_request_when_source_fails_over` | `tests/integration/system_timesync_system_test.cpp:SystemTimesyncSystem.RouterClearsStalePendingRequestWhenSourceFailsOver` |
| `timesync_converges_without_monopolizing_realistic_link_schedulers` | `tests/integration/system_timesync_system_test.cpp:SystemTimesyncSystem.TimesyncConvergesWithoutMonopolizingRealisticLinkSchedulers` |
| `router_merges_partial_network_time_sources` | `tests/integration/system_timesync_system_test.cpp:SystemTimesyncSystem.RouterMergesPartialNetworkTimeSources` |
| `local_master_setters_merge_partial_fields_and_anchor_at_commit_time` | `tests/integration/system_timesync_system_test.cpp:SystemTimesyncSystem.LocalMasterSettersMergePartialFieldsAndAnchorAtCommitTime` |
| `compression_mixed_workload_threaded_system_stability` | `tests/integration/system_timesync_system_test.cpp:SystemTimesyncSystem.CompressionMixedWorkloadThreadedSystemStability` |

### `tests/schema_macro_identity.rs`

| upstream test | C++ port |
| --- | --- |
| `generated_macro_ids_match_runtime_snapshot_and_generic_hashes` | `tests/unit/schema_json_test.cpp:SchemaMacroIdentity.RuntimeSnapshotAndGenericHashes` |

### `tests/schema_reliability.rs`

| upstream test | C++ port |
| --- | --- |
| `single_reliability_enum_parses_all_three_values` | `tests/unit/schema_json_test.cpp:SchemaReliability.SingleReliabilityEnumParsesAllThreeValues` |
| `legacy_boolean_mode_pairs_and_invalid_modes_are_rejected` | `tests/unit/schema_json_test.cpp:SchemaReliability.LegacyBooleanModePairsAndInvalidModesAreRejected` |

### `tests/sender_identity_no_alloc.rs`

| upstream test | C++ port |
| --- | --- |
| `sender_match_rust_and_c_predicates_allocate_nothing` | `tests/alloc/sender_identity_no_alloc_test.cpp:SenderIdentityNoAlloc.SenderMatchRustAndCPredicatesAllocateNothing` |
| `station_match_rust_and_c_predicates_allocate_nothing` | `tests/alloc/sender_identity_no_alloc_test.cpp:SenderIdentityNoAlloc.StationMatchRustAndCPredicatesAllocateNothing` |

### `tests/shared_budget_egress.rs`

| upstream test | C++ port |
| --- | --- |
| `incomplete_catalogs_leave_ordinary_admission_credit` | `tests/integration/shared_budget_egress_test.cpp:SharedBudgetEgress.IncompleteCatalogsLeaveOrdinaryAdmissionCredit` |
| `reliable_owners_and_interleaved_catalogs_both_progress` | `tests/integration/shared_budget_egress_test.cpp:SharedBudgetEgress.ReliableOwnersAndInterleavedCatalogsBothProgress` |
| `forwarding_only_role_preserves_transit_admission` | `tests/integration/shared_budget_egress_test.cpp:SharedBudgetEgress.ForwardingOnlyRolePreservesTransitAdmission` |

### `tests/shared_side_configuration.rs`

| upstream test | C++ port |
| --- | --- |
| `legacy_side_configuration_names_are_interchangeable_without_translation` | `tests/integration/shared_side_configuration_test.cpp:SharedSideConfiguration.LegacySideConfigurationNamesAreInterchangeableWithoutTranslation` |
| `shared_presets_keep_small_link_and_default_reliability_contracts` | `tests/integration/shared_side_configuration_test.cpp:SharedSideConfiguration.SharedPresetsKeepSmallLinkAndDefaultReliabilityContracts` |

### `tests/sole_reference_logger.rs`

| upstream test | C++ port |
| --- | --- |
| `logger_lock_tracks_its_only_reference_before_and_after_utc_is_corrected` | `tests/integration/sole_reference_logger_test.cpp:SoleReferenceLogger.LoggerLockTracksItsOnlyReferenceBeforeAndAfterUtcIsCorrected` |

### `tests/sole_reference_logger/queued_observations.rs`

| upstream test | C++ port |
| --- | --- |
| `archived_observations_survive_forward_calendar_correction` | `tests/integration/sole_reference_logger_test.cpp:SoleReferenceLoggerQueuedObservations.ArchivedObservationsSurviveForwardCalendarCorrection` |
| `archived_observations_survive_backward_calendar_correction` | `tests/integration/sole_reference_logger_test.cpp:SoleReferenceLoggerQueuedObservations.ArchivedObservationsSurviveBackwardCalendarCorrection` |

### `tests/timesync_station_step.rs`

| upstream test | C++ port |
| --- | --- |
| `station_corrections_of_hours_reach_every_board_in_seconds` | `tests/integration/timesync_station_step_test.cpp:TimesyncStationStep.StationCorrectionsOfHoursReachEveryBoardInSeconds` |
| `flight_state_written_after_a_step_back_supersedes_and_pre_step_copies_never_reapply` | `tests/integration/timesync_station_step_test.cpp:TimesyncStationStep.FlightStateWrittenAfterAStepBackSupersedesAndPreStepCopiesNeverReapply` |

### `tests/topology_p2p.rs`

| upstream test | C++ port |
| --- | --- |
| `stream_data_and_response_cross_gateway_without_leaf_address_advertisement` | `tests/integration/topology_p2p_test.cpp:TopologyP2p.StreamDataAndResponseCrossGatewayWithoutLeafAddressAdvertisement` |
| `prepared_stream_data_and_response_cross_gateway_without_leaf_address_advertisement` | `tests/integration/topology_p2p_test.cpp:TopologyP2p.PreparedStreamDataAndResponseCrossGatewayWithoutLeafAddressAdvertisement` |
| `topology_only_hostname_is_a_valid_stream_target_and_expires` | `tests/integration/topology_p2p_test.cpp:TopologyP2p.TopologyOnlyHostnameIsAValidStreamTargetAndExpires` |

### `tests/topology_recovery_headroom.rs`

| upstream test | C++ port |
| --- | --- |
| `router_recovers_small_graph_under_bounded_headroom` | `tests/alloc/topology_recovery_headroom_test.cpp:TopologyRecoveryHeadroom.RouterRecoversSmallGraphUnderBoundedHeadroom` |
| `relay_recovers_small_graph_under_bounded_headroom` | `tests/alloc/topology_recovery_headroom_test.cpp:TopologyRecoveryHeadroom.RelayRecoversSmallGraphUnderBoundedHeadroom` |

### `tests/toside_pending_type_no_alloc.rs`

| upstream test | C++ port |
| --- | --- |
| `queued_toside_inspection_allocates_and_pins_nothing` | `tests/alloc/toside_pending_type_no_alloc_test.cpp:TosidePendingTypeNoAlloc.QueuedTosideInspectionAllocatesAndPinsNothing` |

### `tests/try_tx_queue.rs`

| upstream test | C++ port |
| --- | --- |
| `queue_budget_refusal_and_delivery_order_match_blocking_queue` | `tests/integration/try_tx_queue_test.cpp:TryTxQueue.QueueBudgetRefusalAndDeliveryOrderMatchBlockingQueue` |
| `managed_type_priority_and_deferred_callback_match_blocking_queue` | `tests/integration/try_tx_queue_test.cpp:TryTxQueue.ManagedTypePriorityAndDeferredCallbackMatchBlockingQueue` |
| `held_public_core_refuses_without_waiting_or_admitting_then_retries_exact_packet` | `tests/integration/try_tx_queue_test.cpp:TryTxQueue.HeldPublicCoreRefusesWithoutWaitingOrAdmittingThenRetriesExactPacket` |
| `poisoned_public_core_panics_instead_of_reporting_retryable_busy` | `tests/integration/try_tx_queue_test.cpp:TryTxQueue.PoisonedPublicCorePanicsInsteadOfReportingRetryableBusy` |

### `tests/wire_overhead_report.rs`

| upstream test | C++ port |
| --- | --- |
| `wire_overhead_table` | `tests/integration/wire_overhead_report_test.cpp:WireOverheadReport.WireOverheadTable` |

## Upstream Python tests

Upstream's `tests/*.py` mostly test the Python bindings, the build and
release tooling, or source-tree conventions; none of those exist in this
port. Library behaviour they reach through the bindings is covered by the
Rust and C API tests above.

| upstream file (tests) | C++ port |
| --- | --- |
| `test_c_identity_abi.py` (1) | `tests/abi/identity_abi.c` (ctest `IdentityAbi.RegistryIdsRemainU32WithShortEnums_{normal,short}`) |
| `test_cross_binding_vectors.py` (1) | not ported: the Python leg of the cross-binding vectors; the Rust leg (`tests/cross_binding_vectors.rs`) and the C leg (`c-system-test/src/cross_binding_test.c`, run unmodified against this library) check the same fixture file |
| `test_payload_codec_process.py` (1), `test_runtime_schema_process.py` (1) | not ported: they build and run the Rust integration tests `payload_codec_process` / `runtime_schema_process` with cargo; those tests are ported (see `tests/payload_codec_process.rs` and `tests/runtime_schema_process.rs` above) |
| `test_fec.py` (7), `test_python_crypto_api.py` (6), `test_python_current_api.py` (5), `test_python_parity_api.py` (6), `test_python_topology_export.py` (4), `test_python_callback_reentry.py` (1), `test_python_system_suite.py` (1), `test_binding_parity.py` (3) | not ported: Python binding API (the same library paths are exercised through the C API tests in `tests/capi/`) |
| `test_router_api_parity.py` (2) | not ported: greps upstream's Rust, Python and C-wrapper sources for removed router modes; the port ships upstream's `sedsnet.h` unmodified |
| `test_build_cli.py` (19), `test_cargo_output_directory.py` (2), `test_cmake_inputs.py` (4), `test_embedded_path_remaps.py` (7), `test_windows_docker_linker.py` (2), `test_python_campaign_loader.py` (9) | not ported: upstream's cargo/CMake build tooling |
| `test_ci_publish_guards.py` (4), `test_ci_release_contracts.py` (8), `test_publish_crates.py` (4), `test_publisher_token_handling.py` (1), `test_publisher_verification.py` (13), `test_release_credential_store.py` (20), `test_release_redaction.py` (9) | not ported: upstream's CI and release tooling |
| `test_perf_smoke.py` (10) | not ported: gate logic of upstream's performance smoke script |
| `test_schema_identity.py` (3), `test_telemetry_config_editor.py` (6) | not ported: upstream's Python schema-identity mirror and config editor tools |
| `test_script_layout.py` (4), `test_source_file_size.py` (2) | not ported: upstream source-tree conventions |
