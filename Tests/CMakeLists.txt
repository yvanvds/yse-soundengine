# Tests/ — unit-test suite for YseEngine
# Gated behind YSE_BUILD_TESTS (default OFF); this file is only processed when
# that option is ON.  See the root CMakeLists.txt for the coverage option.

set(YSE_TEST_SOURCES
  main.cpp
  test_sanity.cpp
  support/alloc_probe.cpp
  support/guarded_bytes.cpp
  support/test_alloc_probe.cpp
  support/test_tsan_runtime.cpp
  support/test_timeout_report.cpp
  support/test_temp_root.cpp
  support/thread_names.cpp
  support/spectrum.cpp
  support/test_spectrum.cpp
  support/device_block.cpp
  dsp/test_buffer.cpp
  dsp/test_file_buffer.cpp
  dsp/test_ramp.cpp
  dsp/test_math_scalars.cpp
  dsp/test_math_converters.cpp
  dsp/test_oscillators.cpp
  dsp/test_phasor.cpp
  dsp/test_cycle.cpp
  dsp/test_pink_noise.cpp
  dsp/test_generator_sequences.cpp
  dsp/test_band_limited_random.cpp
  dsp/test_band_limited_oscillators.cpp
  dsp/test_click.cpp
  dsp/test_kink.cpp
  dsp/test_oscillator_bank.cpp
  dsp/test_phase_shapes.cpp
  dsp/test_sample_counter.cpp
  dsp/test_techno.cpp
  dsp/test_updown.cpp
  dsp/test_shape_envelope.cpp
  dsp/test_triggered_ramp.cpp
  dsp/test_phasor_rate.cpp
  dsp/test_phasor_subdiv.cpp
  dsp/test_phasor_stepdiv.cpp
  dsp/test_phasor_swing.cpp
  dsp/test_phasor_twist.cpp
  dsp/test_phasor_what.cpp
  dsp/test_phasor_where.cpp
  dsp/test_step_counter.cpp
  dsp/test_step_function.cpp
  dsp/test_arithmetic_operators.cpp
  dsp/test_accumulator.cpp
  dsp/test_delta.cpp
  dsp/test_degrade.cpp
  dsp/test_downsample.cpp
  dsp/test_overdrive.cpp
  dsp/test_saturator.cpp
  dsp/test_wavetable_set.cpp
  dsp/test_wavetable_oscillator.cpp
  dsp/test_fold.cpp
  dsp/test_scale.cpp
  dsp/test_normalize.cpp
  dsp/test_lookahead_limiter.cpp
  dsp/test_multiband_compressor.cpp
  dsp/test_gain_fader.cpp
  dsp/test_direction.cpp
  dsp/test_edge_detector.cpp
  dsp/test_schmitt_trigger.cpp
  dsp/test_spike_detector.cpp
  dsp/test_zero_crossing.cpp
  dsp/test_peak_tracker.cpp
  dsp/test_moving_average.cpp
  dsp/test_min_max.cpp
  dsp/test_loudness_meter.cpp
  dsp/test_level_meter.cpp
  dsp/test_scope_capture.cpp
  dsp/test_spectrum_analyzer.cpp
  dsp/test_plot_data.cpp
  dsp/test_waveform_view.cpp
  dsp/test_sample_buffer_set.cpp
  dsp/test_file_stream_player.cpp
  dsp/test_file_playlist.cpp
  dsp/test_sfz_sampler.cpp
  dsp/test_file_recorder.cpp
  dsp/test_pitch_tracker.cpp
  dsp/test_sample_capture.cpp
  dsp/test_compare.cpp
  dsp/test_trig.cpp
  dsp/test_rounding.cpp
  dsp/test_bitwise.cpp
  dsp/test_units.cpp
  dsp/test_polar.cpp
  dsp/test_delayLine.cpp
  dsp/test_sampleBuffer.cpp
  dsp/test_sample_access.cpp
  dsp/test_table_lookup.cpp
  dsp/test_transfer_lookup.cpp
  dsp/test_wave_reader.cpp
  dsp/test_fir_filter.cpp
  dsp/test_stutter.cpp
  dsp/test_buffer_recorder.cpp
  dsp/test_buffer_player.cpp
  dsp/test_groove_player.cpp
  dsp/test_grain_player.cpp
  dsp/test_fm_matrix.cpp
  dsp/test_smoother.cpp
  utils/test_atomic.cpp
  utils/test_vector.cpp
  utils/test_lfqueue.cpp
  utils/test_mpmcqueue.cpp
  utils/test_interpolators.cpp
  utils/test_intrusive_list.cpp
  utils/test_object_handoff.cpp
  utils/test_snapshot_handoff.cpp
  utils/test_random.cpp
  utils/test_file_functions.cpp
  internal/test_threadpool.cpp
  internal/test_render_scheduler.cpp
  internal/test_thread_name.cpp
  internal/test_cpu_topology.cpp
  internal/test_log_nothrow.cpp
  internal/test_log_sink_concurrency.cpp
  internal/test_log_injection.cpp
  internal/test_time.cpp
  dsp/test_filters.cpp
  dsp/test_sample_hold.cpp
  dsp/test_sample_hold_memory.cpp
  dsp/test_signal_stash.cpp
  dsp/test_snowfall.cpp
  dsp/test_pulse_train.cpp
  dsp/test_adsr.cpp
  dsp/test_curve_segments.cpp
  dsp/test_line_segments.cpp
  dsp/test_clock_follower.cpp
  dsp/test_beat_span.cpp
  dsp/test_zigzag.cpp
  dsp/test_event_sequencer.cpp
  dsp/test_one_pole.cpp
  dsp/test_lores.cpp
  dsp/test_c_api_dsp_filters.cpp
  dsp/test_c_api_dsp_filter_design.cpp
  dsp/test_c_api_dsp_oscillators.cpp
  dsp/test_c_api_dsp_envelopes.cpp
  dsp/test_c_api_dsp_phasor_toolkit.cpp
  dsp/test_c_api_dsp_operators.cpp
  dsp/test_c_api_dsp_analysis.cpp
  dsp/test_c_api_dsp_delay.cpp
  dsp/test_c_api_dsp_dynamics.cpp
  dsp/test_c_api_dsp_sample_buffer.cpp
  dsp/test_c_api_dsp_sampling.cpp
  dsp/test_c_api_dsp_streaming.cpp
  dsp/test_c_api_dsp_routing.cpp
  dsp/test_c_api_dsp_spectral.cpp
  dsp/test_reson.cpp
  dsp/test_state_variable_filter.cpp
  dsp/test_biquad_coefficients.cpp
  dsp/test_allpass.cpp
  dsp/test_comb.cpp
  dsp/test_dsp_class_guide.cpp
  dsp/test_sample_delay.cpp
  dsp/test_biquad_cascade.cpp
  dsp/test_filter_coefficients.cpp
  dsp/test_crossover.cpp
  dsp/test_filter_bank.cpp
  dsp/test_hilbert.cpp
  dsp/test_frequency_shifter.cpp
  dsp/test_phase_shift.cpp
  dsp/test_slide.cpp
  dsp/test_slew_limiter.cpp
  dsp/test_ramp_smooth.cpp
  dsp/test_signal_selector.cpp
  dsp/test_mix_matrix.cpp
  dsp/test_voice_allocator.cpp
  dsp/test_signal_bus.cpp
  dsp/test_streaming_fft.cpp
  dsp/test_stft.cpp
  dsp/test_vectral.cpp
  dsp/test_frame_delta.cpp
  dsp/test_frame_average.cpp
  dsp/test_frame_list.cpp
  dsp/test_spectral_pitch_shift.cpp
  dsp/test_spectral_freq_shift.cpp
  dsp/test_pitch_shifter.cpp
  dsp/test_retune.cpp
  dsp/test_string_model.cpp
  dsp/test_modal_resonator.cpp
  dsp/test_reed_model.cpp
  dsp/test_drums.cpp
  dsp/test_oversampler.cpp
  dsp/test_analog_filter.cpp
  dsp/test_time_stretch.cpp
  dsp/test_filter_design.cpp
  dsp/test_filter_bands.cpp
  dsp/test_zplane.cpp
  dsp/test_delay.cpp
  dsp/test_envelope.cpp
  dsp/test_lfo_rate_robustness.cpp
  dsp/test_fourier.cpp
  dsp/test_modules.cpp
  dsp/test_module_filters.cpp
  dsp/test_module_delays.cpp
  dsp/test_module_feedback_delay.cpp
  dsp/test_module_chorus.cpp
  dsp/test_module_plate_reverb.cpp
  dsp/test_module_morphing_reverb.cpp
  dsp/test_module_underwater.cpp
  dsp/test_module_parametric_eq.cpp
  dsp/test_module_compressor.cpp
  dsp/test_module_saturation.cpp
  dsp/test_module_lfo.cpp
  dsp/test_module_multichannel.cpp
  dsp/test_module_prepare.cpp
  dsp/test_synth_voice.cpp
  dsp/test_sfz_parser.cpp
  # The check_sfz tool (#1475), run on the committed fixtures.
  dsp/test_sfz_check.cpp
  "${CMAKE_SOURCE_DIR}/tools/check_sfz/sfzCheck.cpp"
  dsp/test_resident_sample.cpp
  dsp/test_sampler_voice.cpp
  dsp/test_ladder_filter.cpp
  dsp/test_va_voice.cpp
  dsp/test_fm_voice.cpp
  dsp/test_dx7_sysex.cpp
  patcher/test_graph.cpp
  patcher/test_nodes.cpp
  patcher/test_patcher_math.cpp
  patcher/test_patcher_compare.cpp
  patcher/test_patcher_bitwise.cpp
  patcher/test_patcher_arithmetic_ops.cpp
  patcher/test_patcher_elementary_math.cpp
  patcher/test_patcher_trig.cpp
  patcher/test_patcher_unit_conversions.cpp
  patcher/test_patcher_drunk.cpp
  patcher/test_patcher_urn.cpp
  patcher/test_patcher_decide.cpp
  patcher/test_patcher_prob.cpp
  patcher/test_patcher_affix.cpp
  patcher/test_patcher_sprintf.cpp
  patcher/test_patcher_substitute.cpp
  patcher/test_patcher_symbol.cpp
  patcher/test_patcher_combine.cpp
  patcher/test_patcher_spell.cpp
  patcher/test_patcher_case.cpp
  patcher/test_patcher_coll.cpp
  patcher/test_patcher_dict.cpp
  patcher/test_patcher_dict_compare.cpp
  patcher/test_patcher_dict_deserialize.cpp
  patcher/test_patcher_dict_group.cpp
  patcher/test_patcher_dict_iter.cpp
  patcher/test_patcher_dict_join.cpp
  patcher/test_patcher_dict_pack.cpp
  patcher/test_patcher_dict_print.cpp
  patcher/test_patcher_dict_route.cpp
  patcher/test_patcher_dict_serialize.cpp
  patcher/test_patcher_dict_slice.cpp
  patcher/test_patcher_dict_strip.cpp
  patcher/test_patcher_dict_unpack.cpp
  patcher/test_patcher_array.cpp
  patcher/test_patcher_array_at.cpp
  patcher/test_patcher_array_length.cpp
  patcher/test_patcher_array_ends.cpp
  patcher/test_patcher_array_position.cpp
  patcher/test_patcher_array_find.cpp
  patcher/test_patcher_array_indexmap.cpp
  patcher/test_patcher_array_permute.cpp
  patcher/test_patcher_array_sort.cpp
  patcher/test_patcher_array_stats.cpp
  patcher/test_patcher_array_slice.cpp
  patcher/test_patcher_array_setops.cpp
  patcher/test_patcher_array_concat.cpp
  patcher/test_patcher_array_fill.cpp
  patcher/test_patcher_array_flatten.cpp
  patcher/test_patcher_array_convert.cpp
  patcher/test_patcher_array_deserialize.cpp
  patcher/test_patcher_array_iter.cpp
  patcher/test_patcher_array_expr.cpp
  patcher/test_patcher_array_compare.cpp
  patcher/test_patcher_array_group.cpp
  patcher/test_patcher_array_replace.cpp
  patcher/test_patcher_array_regexp.cpp
  patcher/test_patcher_array_routepass.cpp
  patcher/test_patcher_array_random.cpp
  patcher/test_patcher_array_stream.cpp
  patcher/test_patcher_array_thin.cpp
  patcher/test_patcher_array_tuplewise.cpp
  patcher/test_patcher_array_wrap.cpp
  patcher/test_patcher_bag.cpp
  patcher/test_patcher_capture.cpp
  patcher/test_patcher_funbuff.cpp
  patcher/test_patcher_table.cpp
  patcher/test_patcher_textfile.cpp
  patcher/test_patcher_qlist.cpp
  patcher/test_patcher_mtr.cpp
  patcher/test_patcher_seq.cpp
  patcher/test_patcher_file_io.cpp
  patcher/test_patcher_delay.cpp
  patcher/test_patcher_pipe.cpp
  patcher/test_patcher_ratelimit.cpp
  patcher/test_patcher_thresh.cpp
  patcher/test_patcher_line.cpp
  patcher/test_patcher_bline.cpp
  patcher/test_patcher_charcode.cpp
  patcher/test_patcher_anal.cpp
  patcher/test_patcher_histo.cpp
  patcher/test_patcher_mean.cpp
  patcher/test_patcher_accum.cpp
  patcher/test_patcher_extremum.cpp
  patcher/test_patcher_running_extremum.cpp
  patcher/test_patcher_param.cpp
  patcher/test_patcher_past.cpp
  patcher/test_patcher_change.cpp
  patcher/test_patcher_togedge.cpp
  patcher/test_patcher_scale.cpp
  patcher/test_patcher_zmap.cpp
  patcher/test_patcher_clip.cpp
  patcher/test_patcher_pong.cpp
  patcher/test_patcher_split.cpp
  patcher/test_patcher_sel.cpp
  patcher/test_patcher_trigger.cpp
  patcher/test_patcher_bangbang.cpp
  patcher/test_patcher_onebang.cpp
  patcher/test_patcher_next.cpp
  patcher/test_patcher_match.cpp
  patcher/test_patcher_uzi.cpp
  patcher/test_patcher_bondo.cpp
  patcher/test_patcher_buddy.cpp
  patcher/test_patcher_swap.cpp
  patcher/test_patcher_phasor.cpp
  patcher/test_patcher_signal_cycle.cpp
  patcher/test_patcher_signal_pink.cpp
  patcher/test_patcher_signal_rand.cpp
  patcher/test_patcher_signal_bl_oscillators.cpp
  patcher/test_patcher_signal_click.cpp
  patcher/test_patcher_signal_kink.cpp
  patcher/test_patcher_signal_oscbank.cpp
  patcher/test_patcher_signal_phase_shapes.cpp
  patcher/test_patcher_signal_count.cpp
  patcher/test_patcher_signal_techno.cpp
  patcher/test_patcher_signal_updown.cpp
  patcher/test_patcher_signal_shape.cpp
  patcher/test_patcher_signal_ramp.cpp
  patcher/test_patcher_signal_rate.cpp
  patcher/test_patcher_signal_subdiv.cpp
  patcher/test_patcher_signal_stepcounter.cpp
  patcher/test_patcher_signal_stepdiv.cpp
  patcher/test_patcher_signal_stepfun.cpp
  patcher/test_patcher_signal_swing.cpp
  patcher/test_patcher_signal_twist.cpp
  patcher/test_patcher_signal_what.cpp
  patcher/test_patcher_signal_where.cpp
  patcher/test_patcher_signal_sah.cpp
  patcher/test_patcher_signal_sash.cpp
  patcher/test_patcher_signal_stash.cpp
  patcher/test_patcher_signal_snowfall.cpp
  patcher/test_patcher_signal_train.cpp
  patcher/test_patcher_signal_adsr.cpp
  patcher/test_patcher_signal_curve.cpp
  patcher/test_patcher_signal_line.cpp
  patcher/test_patcher_signal_zigzag.cpp
  patcher/test_patcher_signal_seq.cpp
  patcher/test_patcher_signal_string.cpp
  patcher/test_patcher_signal_modal.cpp
  patcher/test_patcher_signal_reed.cpp
  patcher/test_patcher_signal_drums.cpp
  patcher/test_patcher_signal_onepole.cpp
  patcher/test_patcher_signal_lores.cpp
  patcher/test_patcher_signal_reson.cpp
  patcher/test_patcher_signal_svf.cpp
  patcher/test_patcher_signal_vafilter.cpp
  patcher/test_patcher_signal_biquad.cpp
  patcher/test_patcher_signal_allpass.cpp
  patcher/test_patcher_signal_comb.cpp
  patcher/test_patcher_signal_delay.cpp
  patcher/test_patcher_signal_cascade.cpp
  patcher/test_patcher_filter_accepts.cpp
  patcher/test_patcher_signal_filtercoeff.cpp
  patcher/test_patcher_signal_cross.cpp
  patcher/test_patcher_signal_fffb.cpp
  patcher/test_patcher_signal_hilbert.cpp
  patcher/test_patcher_signal_freqshift.cpp
  patcher/test_patcher_signal_phaseshift.cpp
  patcher/test_patcher_signal_slide.cpp
  patcher/test_patcher_signal_rampsmooth.cpp
  patcher/test_patcher_signal_gate_selector.cpp
  patcher/test_patcher_signal_matrix.cpp
  patcher/test_patcher_signal_typeroute.cpp
  patcher/test_patcher_signal_send_receive.cpp
  patcher/test_patcher_signal_fft.cpp
  patcher/test_patcher_pfft.cpp
  patcher/test_patcher_signal_vectral.cpp
  patcher/test_patcher_frame_delta.cpp
  patcher/test_patcher_frame_average.cpp
  patcher/test_patcher_frame_list.cpp
  patcher/test_patcher_gizmo.cpp
  patcher/test_patcher_fbinshift.cpp
  patcher/test_patcher_pitchshift.cpp
  patcher/test_patcher_retune.cpp
  patcher/test_patcher_signal_deltaclip.cpp
  patcher/test_patcher_filterdesign.cpp
  patcher/test_patcher_filtergraph.cpp
  patcher/test_patcher_zplane.cpp
  patcher/test_patcher_reverse_modulo.cpp
  patcher/test_patcher_plusequals.cpp
  patcher/test_patcher_signal_delta.cpp
  patcher/test_patcher_signal_degrade.cpp
  patcher/test_patcher_signal_downsamp.cpp
  patcher/test_patcher_signal_overdrive.cpp
  patcher/test_patcher_signal_saturate.cpp
  patcher/test_patcher_signal_wavetable.cpp
  patcher/test_patcher_signal_pong.cpp
  patcher/test_patcher_signal_scale.cpp
  patcher/test_patcher_signal_normalize.cpp
  patcher/test_patcher_signal_limiters.cpp
  patcher/test_patcher_signal_comp.cpp
  patcher/test_patcher_signal_multiband.cpp
  patcher/test_patcher_signal_gain.cpp
  patcher/test_patcher_signal_change.cpp
  patcher/test_patcher_signal_edge.cpp
  patcher/test_patcher_signal_thresh.cpp
  patcher/test_patcher_signal_spike.cpp
  patcher/test_patcher_signal_zerox.cpp
  patcher/test_patcher_signal_peakamp.cpp
  patcher/test_patcher_signal_average.cpp
  patcher/test_patcher_signal_avg.cpp
  patcher/test_patcher_signal_minmax.cpp
  patcher/test_patcher_signal_loudness.cpp
  patcher/test_patcher_signal_meters.cpp
  patcher/test_patcher_signal_scope.cpp
  patcher/test_patcher_signal_spectroscope.cpp
  patcher/test_patcher_signal_plot.cpp
  patcher/test_patcher_waveform.cpp
  patcher/test_patcher_polybuffer.cpp
  patcher/test_patcher_sfplay.cpp
  patcher/test_patcher_playlist.cpp
  patcher/test_patcher_sfizz.cpp
  patcher/test_patcher_sfrecord.cpp
  patcher/test_patcher_signal_number.cpp
  patcher/test_patcher_signal_fzero.cpp
  patcher/test_patcher_signal_capture.cpp
  patcher/test_patcher_signal_compare.cpp
  patcher/test_patcher_signal_trig.cpp
  patcher/test_patcher_signal_math.cpp
  patcher/test_patcher_signal_bitwise.cpp
  patcher/test_patcher_signal_convert.cpp
  patcher/test_patcher_signal_polar.cpp
  patcher/test_patcher_signal_arithmetic.cpp
  patcher/test_patcher_signal_sig.cpp
  patcher/test_patcher_signal_loops.cpp
  patcher/test_patcher_tapin_tapout.cpp
  patcher/test_patcher_buffer.cpp
  patcher/test_patcher_shared_names.cpp
  patcher/test_patcher_info.cpp
  patcher/test_patcher_stretch.cpp
  patcher/test_patcher_sfinfo.cpp
  patcher/test_patcher_peek_poke.cpp
  patcher/test_patcher_index.cpp
  patcher/test_patcher_signal_table.cpp
  patcher/test_patcher_lookup.cpp
  patcher/test_patcher_wave.cpp
  patcher/test_patcher_buffir.cpp
  patcher/test_patcher_stutter.cpp
  patcher/test_patcher_record.cpp
  patcher/test_patcher_play.cpp
  patcher/test_patcher_groove.cpp
  patcher/test_patcher_grains.cpp
  patcher/test_patcher_phasegroove.cpp
  patcher/test_patcher_snapshot.cpp
  patcher/test_patcher_armed_outlets.cpp
  patcher/test_patcher_cycle.cpp
  patcher/test_patcher_bucket.cpp
  patcher/test_patcher_spray.cpp
  patcher/test_patcher_pack.cpp
  patcher/test_patcher_pak.cpp
  patcher/test_patcher_unpack.cpp
  patcher/test_patcher_zl.cpp
  patcher/test_patcher_join.cpp
  patcher/test_patcher_unjoin.cpp
  patcher/test_patcher_iter.cpp
  patcher/test_patcher_listfunnel.cpp
  patcher/test_patcher_forward.cpp
  patcher/test_patcher_funnel.cpp
  patcher/test_patcher_decode.cpp
  patcher/test_patcher_router.cpp
  patcher/test_patcher_matrix.cpp
  patcher/test_patcher_routepass.cpp
  patcher/test_patcher_route.cpp
  patcher/test_patcher_value.cpp
  patcher/test_message_scheduler.cpp
  patcher/test_patcher_clock_bridge.cpp
  patcher/test_patcher_signal_clock.cpp
  patcher/test_patcher_transport.cpp
  patcher/test_patcher_setclock.cpp
  patcher/test_patcher_host_owned_clock.cpp
  patcher/test_patcher_when.cpp
  patcher/test_patcher_translate.cpp
  patcher/test_patcher_timepoint.cpp
  patcher/test_patcher_tempo.cpp
  patcher/test_patcher_clocker.cpp
  patcher/test_patcher_collisions.cpp
  patcher/test_patcher_either_order.cpp
  patcher/test_patcher_note_pairs.cpp
  patcher/test_patcher_midi_senders.cpp
  patcher/test_patcher_number_objects.cpp
  patcher/test_patcher_list_collisions.cpp
  patcher/test_patcher_text_collisions.cpp
  patcher/test_patcher_store_collisions.cpp
  patcher/test_patcher_shared_stores.cpp
  patcher/test_patcher_object_collisions.cpp
  patcher/test_patcher_carried_notes.cpp
  patcher/test_patcher_two_inlets.cpp
  patcher/test_patcher_waiting_places.cpp
  patcher/test_patcher_mixed_objects.cpp
  patcher/test_patcher_timer.cpp
  patcher/test_patcher_slide.cpp
  patcher/test_patcher_expr.cpp
  patcher/test_patcher_vexpr.cpp
  patcher/test_patcher_if.cpp
  patcher/test_patcher_regexp.cpp
  patcher/test_patcher_linedrive.cpp
  patcher/test_patcher_midiin.cpp
  patcher/test_patcher_midicodec.cpp
  patcher/test_patcher_midiout.cpp
  patcher/test_patcher_sysex.cpp
  patcher/test_patcher_bendout.cpp
  patcher/test_patcher_polypressure.cpp
  patcher/test_patcher_xmidi.cpp
  patcher/test_patcher_rpn.cpp
  patcher/test_patcher_mpe.cpp
  patcher/test_patcher_midiinfo.cpp
  patcher/test_patcher_midiflush.cpp
  patcher/test_patcher_makenote.cpp
  patcher/test_patcher_stripnote.cpp
  patcher/test_patcher_flush.cpp
  patcher/test_patcher_sustain.cpp
  patcher/test_patcher_poly.cpp
  patcher/test_patcher_borax.cpp
  patcher/test_patcher_offer.cpp
  patcher/test_patcher_offline.cpp
  patcher/test_patcher_dial.cpp
  patcher/test_patcher_incdec.cpp
  patcher/test_patcher_print.cpp
  patcher/test_patcher_loadbang.cpp
  patcher/test_patcher_subpatcher.cpp
  patcher/test_patcher_subpatcher_signal.cpp
  patcher/test_patcher_teardown.cpp
  patcher/test_patcher_tutorials.cpp
  patcher/test_math_wrappers.cpp
  patcher/test_dsp_objects.cpp
  patcher/test_patcher_fresh_state.cpp
  patcher/test_generic_objects.cpp
  patcher/test_gui_objects.cpp
  patcher/test_patcher_gui_protocol.cpp
  patcher/test_patcher_rslider.cpp
  patcher/test_patcher_xyslider.cpp
  patcher/test_patcher_multislider.cpp
  patcher/test_patcher_matrixctrl.cpp
  patcher/test_patcher_function.cpp
  patcher/test_patcher_kslider.cpp
  patcher/test_patcher_nslider.cpp
  patcher/test_patcher_nodes.cpp
  patcher/test_patcher_itemlist.cpp
  patcher/test_patcher_labelswitch.cpp
  patcher/test_patcher_textedit.cpp
  patcher/test_patcher_preset.cpp
  patcher/test_doc_coverage.cpp
  patcher/test_c_api_metadata.cpp
  patcher/test_patcher_bus.cpp
  patcher/test_patcher_graphstate.cpp
  patcher/test_patcher_signal_inlets.cpp
  patcher/test_patcher_setparams.cpp
  patcher/test_patcher_value_queue.cpp
  patcher/test_patcher_concurrency.cpp
  patcher/test_patcher_object_races.cpp
  patcher/test_patcher_feedback_loop.cpp
  patcher/test_patcher_adc.cpp
  patcher/test_patcher_audio_io.cpp
  patcher/test_patcher_subpatch_mute.cpp
  patcher/test_patcher_poly_voices.cpp
  patcher/test_patcher_polymidiin.cpp
  patcher/test_patcher_poly_surface.cpp
  patcher/test_patcher_dsp_status.cpp
  patcher/test_patcher_sync.cpp
  patcher/test_timerthread.cpp
  channel/test_channel.cpp
  channel/test_channel_concurrency.cpp
  channel/test_channel_metering.cpp
  channel/test_channel_bus.cpp
  channel/test_channel_layout.cpp
  channel/test_layout_change.cpp
  channel/test_channel_dsp.cpp
  channel/test_channel_sends.cpp
  channel/test_render_golden.cpp
  channel/test_voice_slices.cpp
  channel/test_channel_underwater.cpp
  channel/test_c_api_channel.cpp
  sound/test_sound_state.cpp
  sound/test_sound_streaming.cpp
  sound/test_sound_bufferrace.cpp
  sound/test_sound_multichannel_buffer.cpp
  sound/test_sound_buffer_release.cpp
  sound/test_sound_paused_release.cpp
  sound/test_sound_dsp_release.cpp
  sound/test_sound_virtual_fade.cpp
  sound/test_sound_virtual_stop.cpp
  sound/test_sound_stop_rewind.cpp
  sound/test_sound_fade_no_time.cpp
  sound/test_sound_time_no_file.cpp
  sound/test_sound_doppler.cpp
  sound/test_sound_impl.cpp
  sound/test_sound_concurrency.cpp
  sound/test_sound_bufferIO.cpp
  sound/test_sound_manager.cpp
  sound/test_sound_file_gc.cpp
  sound/test_sound_bus.cpp
  sound/test_virtual_finder.cpp
  sound/test_manager_alloc.cpp
  sound/test_insert_detach.cpp
  sound/test_insert_prepare.cpp
  synth/test_synth.cpp
  synth/test_synth_keyboard.cpp
  synth/test_synth_close.cpp
  synth/test_synth_positioning.cpp
  synth/test_synth_handlers.cpp
  synth/test_synth_mono.cpp
  synth/test_synth_mpe.cpp
  synth/test_synth_mode_messages.cpp
  synth/test_synth_bus.cpp
  synth/test_patcher_voice.cpp
  synth/test_patcher_voice_synth.cpp
  synth/test_sample_stream.cpp
  synth/test_voice_parameters.cpp
  synth/test_component_drift.cpp
  synth/test_string_voice.cpp
  synth/test_modal_voice.cpp
  synth/test_reed_voice.cpp
  synth/test_wavetable_voice.cpp
  synth/test_drum_voice.cpp
  synth/test_granular_voice.cpp
  synth/test_matrix_fm_voice.cpp
  # The render_voice tool (#1586).
  synth/test_render_voice.cpp
  "${CMAKE_SOURCE_DIR}/tools/render_voice/voiceRender.cpp"
  synth/test_c_api_synth.cpp
  synth/test_c_api_instrument.cpp
  dsp/test_panner.cpp
  reverb/test_reverb_dsp.cpp
  reverb/test_reverb_concurrency.cpp
  midi/test_midi_bytes.cpp
  midi/test_midifile.cpp
  midi/test_midifile_concurrency.cpp
  midi/test_midifile_alloc.cpp
  midi/test_devicemanager.cpp
  midi/test_midi_in.cpp
  midi/test_midi_out_sender.cpp
  midi/test_midi_synth_routing.cpp
  midi/test_midi_synth.cpp
  music/test_scale.cpp
  music/test_note.cpp
  music/test_motif.cpp
  music/test_scale_motif_lifetime.cpp
  music/test_player_alloc.cpp
  music/test_player_synth.cpp
  music/test_c_api_player.cpp
  listener/test_listener.cpp
  listener/test_listener_concurrency.cpp
  io/test_bufferIO.cpp
  io/test_callback_counter.cpp
  system/test_named_bus.cpp
  system/test_c_api_bus.cpp
  system/test_c_api_surface.cpp
  system/test_device_layer.cpp
  system/test_system_active_state.cpp
  system/test_offline_session.cpp
  system/test_device_refresh.cpp
  system/test_lifecycle.cpp
  system/test_log_file_sink.cpp
  system/test_render_placement.cpp
  clock/test_domain_clocks.cpp
  clip/test_clip_transport.cpp
  clip/test_c_api_clip.cpp
  # Low-coverage c_api surface (issue #568) — one `capilowcov` suite spread
  # across the subsystem directories the wrapped TUs belong to.
  dsp/test_c_api_dsp.cpp
  music/test_c_api_music.cpp
  midi/test_c_api_midi.cpp
  patcher/test_c_api_patcher.cpp
  system/test_c_api_lowcov.cpp
  integration/test_device.cpp
  integration/test_content_pack.cpp
  integration/test_synth_demos.cpp
  python/test_c_api_python.cpp
)

# Embedded-CPython runtime tests (issue #124) — only when the option is ON.
# The TU is guarded by YSE_ENABLE_PYTHON, which propagates from yse_objects
# (defined PUBLIC there) to this target via the yse_objects link below.
if(YSE_ENABLE_PYTHON)
  list(APPEND YSE_TEST_SOURCES python/test_script_runtime.cpp)
  list(APPEND YSE_TEST_SOURCES python/test_yse_module.cpp)
endif()

# Docs-coverage guard for the C-API reference (issue #398). Reads the source
# tree at test runtime (yse_c headers + documentation/source/api/c_api.rst)
# via the YSE_REPO_ROOT define below, which has no equivalent on an Android
# device — desktop only. Runs in the `system` suite and the monolithic entry.
if(NOT ANDROID)
  list(APPEND YSE_TEST_SOURCES system/test_api_doc_coverage.cpp)
  set_source_files_properties(system/test_api_doc_coverage.cpp PROPERTIES
    COMPILE_DEFINITIONS "YSE_REPO_ROOT=\"${CMAKE_SOURCE_DIR}\""
  )
  # The patcher tutorials' test (issue #883) loads the patch file tutorial 05
  # walks through from TestResources/. Its other cases need no files and also
  # run on Android.
  set_source_files_properties(patcher/test_patcher_tutorials.cpp PROPERTIES
    COMPILE_DEFINITIONS "YSE_REPO_ROOT=\"${CMAKE_SOURCE_DIR}\""
  )
  # Tutorial 16's test does the same with its patch (issue #1479).
  set_source_files_properties(synth/test_patcher_voice_synth.cpp PROPERTIES
    COMPILE_DEFINITIONS "YSE_REPO_ROOT=\"${CMAKE_SOURCE_DIR}\""
  )
  # Each needs a process of its own (issues #1578, #1580), which Android does not
  # give.
  list(APPEND YSE_TEST_SOURCES synth/test_exit_order.cpp midi/test_midi_exit_order.cpp)
endif()

if(ANDROID)
  # NativeActivity dynamically loads the test runner as libyse_tests.so. The
  # NDK ships android_native_app_glue (translates ANativeActivity callbacks
  # into a polled event queue consumable from android_main()); we compile its
  # single C source directly into the library.
  add_library(yse_tests SHARED
    ${YSE_TEST_SOURCES}
    support/android_asset_bridge.cpp
    "${CMAKE_ANDROID_NDK}/sources/android/native_app_glue/android_native_app_glue.c"
  )
  target_include_directories(yse_tests PRIVATE
    "${CMAKE_ANDROID_NDK}/sources/android/native_app_glue"
  )
  target_link_libraries(yse_tests PRIVATE android)
  # android_native_app_glue.c uses ANativeActivity_onCreate as its entry
  # symbol; the linker would otherwise drop it as unused (no static refs).
  target_link_options(yse_tests PRIVATE "-u" "ANativeActivity_onCreate")
else()
  add_executable(yse_tests ${YSE_TEST_SOURCES})
endif()

# doctest is header-only; expose it as an INTERFACE library so the include path
# is propagated to any future test targets without repetition.
add_library(doctest INTERFACE)
target_include_directories(doctest INTERFACE
  ${CMAKE_SOURCE_DIR}/dependencies
)

target_include_directories(yse_tests PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}
  "${CMAKE_SOURCE_DIR}/tools/check_sfz"
  "${CMAKE_SOURCE_DIR}/tools/render_voice"
)

target_link_libraries(yse_tests
  PRIVATE
    yse_objects   # direct object linkage: full symbol access without API export boundary
    doctest
    yse::sndfile  # test_sound_streaming.cpp needs sndfile.hh (fixture writer + INTERNAL::soundFile)
)

# test_sound_streaming.cpp drives INTERNAL::soundFile directly, whose header is
# gated behind LIBSOUNDFILE_BACKEND (defined PRIVATE on yse_objects). Enable the
# gate for just this one TU so the rest of the suite is unaffected (issue #185).
set_source_files_properties(sound/test_sound_streaming.cpp PROPERTIES
  COMPILE_DEFINITIONS LIBSOUNDFILE_BACKEND
)

# test_sound_bufferrace.cpp also drives INTERNAL::soundFile directly (the
# DSP::buffer-backed read path, issue #286), so it needs the same gate enabled.
set_source_files_properties(sound/test_sound_bufferrace.cpp PROPERTIES
  COMPILE_DEFINITIONS LIBSOUNDFILE_BACKEND
)

# test_sound_multichannel_buffer.cpp drives INTERNAL::soundFile directly too
# (the MULTICHANNELBUFFER-backed create/read path, issue #658), so it needs the
# same gate. Its public-API half compiles either way; only the white-box cases
# are behind #if LIBSOUNDFILE_BACKEND.
set_source_files_properties(sound/test_sound_multichannel_buffer.cpp PROPERTIES
  COMPILE_DEFINITIONS LIBSOUNDFILE_BACKEND
)

# test_device_layer.cpp drives DEVICE::Manager() and its static paCallback
# directly (issue #418). Both are declared in device/portaudioDeviceManager.h,
# which is gated behind PORTAUDIO_BACKEND — defined PRIVATE on yse_objects, so
# it does not reach test sources. Enable the gate for just this TU, same
# treatment as LIBSOUNDFILE_BACKEND above, and add PortAudio's include path
# since the header pulls in portaudio.h. Desktop only: Android builds the Oboe
# backend instead, and the TU's PortAudio cases compile out there, leaving the
# descriptor / setup / AudioTest cases which need no backend.
if(NOT ANDROID)
  set_source_files_properties(system/test_device_layer.cpp PROPERTIES
    COMPILE_DEFINITIONS PORTAUDIO_BACKEND
  )
  # test_device_refresh.cpp (issue #1026) checks the engine's device list
  # against PortAudio's own enumeration, so it includes portaudio.h under the
  # same gate.
  set_source_files_properties(system/test_device_refresh.cpp PROPERTIES
    COMPILE_DEFINITIONS PORTAUDIO_BACKEND
  )
  # integration/test_device.cpp (issue #1214) reads the width of the stream a
  # real open started, which DEVICE::Manager() reports.
  set_source_files_properties(integration/test_device.cpp PROPERTIES
    COMPILE_DEFINITIONS PORTAUDIO_BACKEND
  )
  # sound/test_sound_paused_release.cpp renders blocks as a device does, through
  # DEVICE::Manager(): an offline render waits for a stream (issue #1683).
  set_source_files_properties(sound/test_sound_paused_release.cpp PROPERTIES
    COMPILE_DEFINITIONS PORTAUDIO_BACKEND
  )
  # support/device_block.cpp does the same for the tests that hold the background
  # pool: every offline block waits for that (issue #1684).
  set_source_files_properties(support/device_block.cpp PROPERTIES
    COMPILE_DEFINITIONS PORTAUDIO_BACKEND
  )
  target_include_directories(yse_tests PRIVATE ${PortAudio_INCLUDE_DIRS})
endif()

target_compile_features(yse_tests PRIVATE cxx_std_17)

# Link the C++ runtime statically on MinGW (issue #697).
#
# support/alloc_probe replaces the global operator new to count allocations on
# the paths that must not make any. PE/COFF has no cross-image symbol
# interposition, so with a dynamically linked libc++ the explicitly
# instantiated std::basic_string<char> stayed inside libc++.dll, where its
# allocations resolve to that DLL's own operator new — past the replacement.
# Every "this audio path allocates nothing" assertion aimed at a string build
# (a log message above all) then passed by construction. Pulling the runtime
# into the binary puts those instantiations back under the replacement;
# support/test_alloc_probe.cpp measures that it worked, so losing it again
# fails the suite instead of going quiet.
#
# ELF targets (Linux, Android) preempt across shared objects already and are
# left on their normal dynamic runtime, which is also what the sanitizer legs
# and the shipped library use.
if(MINGW)
  target_link_options(yse_tests PRIVATE -static-libstdc++)
endif()

# The measurements of the DSP tests (issue #1623). At -O0 and with the coverage counters
# these loops took a seventh of the time of the older DSP cases in the coverage job, and
# more of the newer ones. They are no engine code, so neither helps there. A sanitizer
# still sees them.
if(NOT MSVC)
  set(_yse_spectrum_options -O2)
  if(YSE_ENABLE_COVERAGE)
    list(APPEND _yse_spectrum_options -fno-profile-arcs -fno-test-coverage)
  endif()
  set_source_files_properties(support/spectrum.cpp PROPERTIES
    COMPILE_OPTIONS "${_yse_spectrum_options}"
  )
endif()

# doctest uses __COUNTER__, which Clang warns about as a C2y extension.
# Suppress it here rather than editing the vendored header. The NDK's bundled
# Clang doesn't recognise -Wno-c2y-extensions (older diagnostic name), so skip
# on Android where -Wunknown-warning-option would otherwise fire on every TU.
if(NOT ANDROID)
  target_compile_options(yse_tests PRIVATE $<$<CXX_COMPILER_ID:Clang>:-Wno-c2y-extensions>)
endif()

# Put the test binary in the same directory as the shared library so the OS
# dynamic-loader finds libyse.dll / libyse.so at runtime without extra rpath
# or PATH manipulation.
set_target_properties(yse_tests PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)

# Register with CTest. Skipped on Android — the test runner is a .so loaded by
# NativeActivity, not an executable, so CTest cannot drive it directly.
if(NOT ANDROID)
add_test(
  NAME    yse_unit_tests
  # `lifecycle`, `synthlifecycle`, `synthcapi`, `midisynth`, `playersynth` and
  # `playercapi` are excluded alongside `integration`: they drive System::close(),
  # which permanently stops the global thread pools and would break every later
  # suite sharing this process. Each runs in its own process via yse_tests_lifecycle
  # / yse_tests_synthlifecycle / yse_tests_synthcapi / yse_tests_midisynth /
  # yse_tests_playersynth / yse_tests_playercapi.
  #
  # The `* concurrency: *` stress cases run here again (issue #304). They were
  # temporarily excluded when the crowded ~1100-case process flaked (hang or
  # SIGSEGV) in the channel two-thread churn case; the root cause turned out to
  # be the channel impl ctor leaving `objectStatus` uninitialised, letting the
  # slow-pool deleteJob free a node mid-construction (issue #336, fixed in
  # PR #337). With that fixed, running the stress cases in this warm-heap,
  # thread-churning process is deliberate coverage — it is exactly the
  # environment that exposed #336 — on top of the dedicated
  # yse_tests_concurrency entry and the per-suite entries.
  # `sendstress` is excluded too: like the lifecycle suites it drives
  # System::initOffline() (process-global engine state), so it must run in its
  # own process (yse_tests_sendstress) rather than in this shared one.
  # `channelcapi` (issue #166 C-API channel-DSP/send surface) is excluded for
  # the same reason — it drives yse_system_init_offline() and runs in its own
  # process (yse_tests_channelcapi).
  # `clock` (issue #249 domain clocks) is excluded too: its cases drive
  # CLOCK::Manager().update() directly on the test thread to advance beats
  # deterministically, which would race a live audio thread from another suite
  # in this shared process. It runs isolated in yse_tests_clock.
  # `clip` (issue #250 clip transport) is excluded for the same reason as
  # `clock`: its cases drive CLOCK::Manager().update() / CLIP::Manager().update()
  # directly on the test thread. It runs isolated in yse_tests_clip.
  # `buscapi` (issue #389 host bus tap C API) is excluded like the other
  # c-api lifecycle suites: it drives yse_system_init_offline()/close() —
  # the tap-invalidation-at-close contract is part of the surface under
  # test — so it runs in its own process (yse_tests_buscapi).
  # `capisurface` (issue #417 device/reverb/log/listener/buffer-io C API) is
  # excluded for the same family of reasons: it drives
  # yse_system_init_offline(), swaps the process-global log sink, and installs
  # the process-global BufferIO VFS hooks. It runs in its own process
  # (yse_tests_capisurface).
  # `logsafety` (issue #433 noexcept destructor logging, issue #820 sink
  # threading) is excluded for the log-sink half of that same reason: it
  # installs a sink that throws on every message, and then one that four
  # threads emit into at once, neither of which any other suite logging
  # concurrently in this process — a live audio thread above all — would
  # survive. It runs in its own process (yse_tests_logsafety).
  # `devicelayer` (issue #418 device / audio-IO layer) is excluded for the same
  # family of reasons: it drives System::initOffline(), mutates the global
  # DEVICE::Manager() singleton (updateDeviceList / close / pause / resume) and
  # calls paCallback on the test thread. It runs in its own process
  # (yse_tests_devicelayer).
  # `capilowcov` / `capilowcovlife` (issue #568 low-coverage c_api surface) are
  # excluded for the same family of reasons as `capisurface`: the suite drives
  # yse_system_init_offline() and mutates process-global engine state (channels,
  # sounds, clocks, the device manager), and its teardown half calls
  # yse_system_close_current_device() / yse_system_close(). They run in
  # yse_tests_capilowcov and yse_tests_capilowcovlife.
  # `offlinesession` (issue #719 offline-session device contract) is excluded
  # for two reasons at once: it drives System::init()/close() cycles, and it
  # needs a process where PortAudio is up — the exact opposite of what
  # `devicelayer` needs. It runs in yse_tests_offlinesession.
  # `devicerefresh` (issue #1026 device enumeration without a stream) needs a
  # process where PortAudio has never been initialised, like `devicelayer`, and
  # drives System::init()/close() cycles. It runs in yse_tests_devicerefresh.
  COMMAND yse_tests --test-suite-exclude=integration,lifecycle,synthlifecycle,synthpositioning,synthhandlers,synthmono,synthbus,patchervoicesynth,exitorder,midiexitorder,samplestream,synthcapi,instrumentcapi,midisynth,playersynth,playercapi,sendstress,channelcapi,synthdemos,clock,clip,buscapi,capisurface,logsafety,devicelayer,offlinesession,devicerefresh,capilowcov,capilowcovlife --duration=true
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
# The timeout kills a hung process, not a slow one, so it is sized like the
# workflow caps (#621): at least 3x the observed p90 and 2x the worst observed
# run, rounded up to 5 minutes. The slowest build is the coverage one of
# build.yml's "Build and analyze" job. There this entry took 100 s at the end
# of October and 256-310 s by 2026-12-04 on GitHub's fast runner tier, 470-512 s
# on the middle tier, and on the slow tier (yse_tests_clock ~42 s instead of
# ~13) it ran past the old 600 s on 2026-12-04: run 47448920122 was killed
# after 586 s of completed cases, still going. Its yse_tests_dsp and
# yse_tests_patcher took 2.9x their fast-tier times, so the whole entry needs
# about 800 s there (issue #1327). p90 505 -> 1515, worst ~800 -> 1600, so 1800.
# Re-check it when the fast-tier time has moved by more than ~25%: the suite
# grew 2.6x in the five weeks before #1327.
# Re-checked 2026-12-28 (#1623), when it took 331 s on the fast tier: over the 76
# passes since 2026-12-12 p90 725 -> 2175 and worst 1008 -> 2016, so 2400.
# yse_tests_dsp has p90 415 -> 1245 and worst 639 -> 1277, which ctest's default
# of 1500 covers.
set_tests_properties(yse_unit_tests PROPERTIES TIMEOUT 2400)

# The refusal that keeps the entry above from being bypassed (issue #712).
#
# Running `yse_tests` with no filter puts every suite the entry above excludes
# back into one process, and that run does not merely fail — it faults with an
# access violation after ~168 s, which is how a half-dead yse_tests.exe ends up
# holding bin/yse_tests.exe against the next link. main() refuses instead.
#
# Both properties are load-bearing. PASS_REGULAR_EXPRESSION checks it is the
# refusal talking (and, by superseding the exit code, tolerates the deliberate
# non-zero status); TIMEOUT is what makes the case fail without the fix, where
# the bare run neither prints this nor returns for those ~168 s. Deliberately
# generous: an unrefused run is three orders of magnitude over it, so the
# margin costs nothing and cannot flake on a loaded machine.
add_test(
  NAME    yse_tests_monolithic_refused
  COMMAND yse_tests
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_monolithic_refused PROPERTIES
  PASS_REGULAR_EXPRESSION "refusing to run the whole suite in one process"
  TIMEOUT 30
  LABELS tests
)

# The opt-in content-pack fetch (issue #1468), against a made-up library served
# from file:// URLs. Needs neither the network nor yse_tests.
if(NOT ANDROID)
  add_test(
    NAME    yse_content_pack_fetch
    COMMAND "${CMAKE_COMMAND}"
            "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/content_pack_fetch"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_content_pack_fetch.cmake"
  )
  set_tests_properties(yse_content_pack_fetch PROPERTIES LABELS tests)
endif()

# Engine init/close lifecycle (issue #132). Isolated in its own process because
# System::close() tears down process-global state (thread pools, named bus) that
# the rest of the suite assumes stays up. Uses initOffline(), so no audio
# hardware is needed and it runs in CI.
add_test(
  NAME    yse_tests_lifecycle
  COMMAND yse_tests --test-suite=lifecycle
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_lifecycle PROPERTIES LABELS lifecycle)

# build.yml's "Build and analyze" job leaves this entry out, because yse_unit_tests
# runs the `dsp` suite too (#1624). So don't exclude `dsp` from yse_unit_tests: the
# coverage would lose it.
add_test(
  NAME    yse_tests_dsp
  COMMAND yse_tests --test-suite=dsp
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_dsp PROPERTIES LABELS dsp)

# Domain clocks (issue #249). Isolated in its own process: the cases drive
# CLOCK::Manager().update() directly to advance beats deterministically, so
# they must not share a process with a suite that runs a live audio thread
# (which would also tick the clock manager). No audio device needed.
add_test(
  NAME    yse_tests_clock
  COMMAND yse_tests --test-suite=clock
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_clock PROPERTIES LABELS clock)

# Clip transport (issue #250). Isolated for the same reason as the clock suite:
# the cases drive CLOCK::Manager().update() / CLIP::Manager().update() directly
# on the test thread. No audio device needed.
add_test(
  NAME    yse_tests_clip
  COMMAND yse_tests --test-suite=clip
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_clip PROPERTIES LABELS clip)

add_test(
  NAME    yse_tests_utils
  COMMAND yse_tests --test-suite=utils
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_utils PROPERTIES LABELS utils)

# Self-test for support/alloc_probe (issues #697, #701). Registered on its own
# rather than folded into another suite because of what a failure means: not
# that an engine path regressed, but that the probe stopped measuring what it
# claims to — that it went blind to a shape of allocation, at which point every
# "this audio path allocates nothing" assertion resting on it is vacuous, or
# that it stopped being scoped to the thread that armed it, at which point those
# same assertions can fail on unrelated background-pool work. Worth reading as
# its own line in the ctest output. Needs no engine session.
add_test(
  NAME    yse_tests_probe
  COMMAND yse_tests --test-suite=probe
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_probe PROPERTIES LABELS tests)

# The TSan runtime's destroy-of-a-locked-mutex path (issue #1263), registered on
# its own because a failure wedges the runtime: the short timeout is the failure
# signal, and no other suite shares the process. The one case compiles only under
# TSan, so this entry matches nothing in the other builds. Needs no engine session.
add_test(
  NAME    yse_tests_tsanruntime
  COMMAND yse_tests --test-suite=tsanruntime
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_tsanruntime PROPERTIES LABELS tests TIMEOUT 60)

add_test(
  NAME    yse_tests_patcher
  COMMAND yse_tests --test-suite=patcher --duration=true
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
# Sized by the same rule as yse_unit_tests above (issue #1327). In the coverage
# job this entry takes 78-91 s on the fast runner tier, 144-159 s on the middle
# one and 227 s on the slow one (run 47448920122), which left 300 s with 1.3x
# headroom. p90 152 -> 456, worst 227 -> 454, so 600. Re-checked with the entry
# above (#1623): p90 214 -> 641, worst 266 -> 532, so 900.
set_tests_properties(yse_tests_patcher PROPERTIES LABELS patcher TIMEOUT 900)

# Patcher concurrency stress test (issue #229), registered on its own so the
# TSan CI leg can target just it (`ctest -R yse_tests_patcher_concurrency`)
# without paying for the whole suite under a 20-30x slowdown — the `concurrency`
# label is shared with the channel/sound/reverb concurrency tests, so the
# sanitizer presets match by name, not by label. It also runs as part of
# yse_tests_patcher, which is what the ASan leg runs in full since issue #727:
# every `concurrency:*` case lives in TEST_SUITE("patcher"), so the wide ASan
# gate strictly subsumes this one and the two are not run twice.
add_test(
  NAME    yse_tests_patcher_concurrency
  COMMAND yse_tests --test-case=concurrency:* --duration=true
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_patcher_concurrency PROPERTIES LABELS "patcher;concurrency" TIMEOUT 300)

add_test(
  NAME    yse_tests_channel
  COMMAND yse_tests --test-suite=channel
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_channel PROPERTIES LABELS channel)

# Render golden test (issue #857): the mix must be bit-identical for 0, 1, 2
# and N render workers — the correctness oracle for the render-scheduler work
# (epic #856). Also part of the monolithic yse_unit_tests entry, and so of the
# dev-push TSan sweep; this entry is what the per-PR TSan gate runs. In its own
# process it is always the only renderer; in the shared one it skips if an
# earlier suite left a live audio stream running (never on headless CI).
add_test(
  NAME    yse_tests_rendergolden
  COMMAND yse_tests --test-suite=rendergolden
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_rendergolden PROPERTIES LABELS "channel;concurrency" TIMEOUT 300)

add_test(
  NAME    yse_tests_sound
  COMMAND yse_tests --test-suite=sound
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_sound PROPERTIES LABELS sound)

add_test(
  NAME    yse_tests_reverb
  COMMAND yse_tests --test-suite=reverb
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_reverb PROPERTIES LABELS reverb)

add_test(
  NAME    yse_tests_synth
  COMMAND yse_tests --test-suite=synth
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_synth PROPERTIES LABELS synth)

# Synth engine-close / offline lifecycle tests. Isolated in their own process
# for the same reason as yse_tests_lifecycle: they drive System::close(). Kept
# separate from the `lifecycle` process on purpose (see test_synth_close.cpp).
add_test(
  NAME    yse_tests_synthlifecycle
  COMMAND yse_tests --test-suite=synthlifecycle
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_synthlifecycle PROPERTIES LABELS "synth;lifecycle")

# Per-note positioned-sound infrastructure (issue #169). Isolated in its own
# process for the same reason as yse_tests_synthlifecycle: the note-storm, steal,
# and close-mid-swarm cases drive System::initOffline()/close(), which tear down
# process-global state the rest of the suite assumes stays up (#298). This is the
# process the ASan/TSan CI runs (tools/ci-linux/) to catch note-rate lifecycle
# races. initOffline() needs no audio hardware, so it runs in CI.
add_test(
  NAME    yse_tests_synthpositioning
  COMMAND yse_tests --test-suite=synthpositioning
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_synthpositioning PROPERTIES LABELS "synth;lifecycle")

# Position handlers (issue #170). Isolated in its own process for the same reason
# as yse_tests_synthpositioning: the lifecycle / steal cases drive
# System::initOffline()/close(). This process also runs under ASan/TSan in
# tools/ci-linux/ to catch handler-lifetime races. initOffline() needs no audio
# hardware, so it runs in CI.
add_test(
  NAME    yse_tests_synthhandlers
  COMMAND yse_tests --test-suite=synthhandlers
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_synthhandlers PROPERTIES LABELS "synth;lifecycle")

# Mono modes and glides for every voice type, behind a sound (issue #1588).
# Isolated in its own process for the same reason: every case drives
# System::initOffline()/close(). The cases without an engine are in
# yse_tests_synth.
add_test(
  NAME    yse_tests_synthmono
  COMMAND yse_tests --test-suite=synthmono
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_synthmono PROPERTIES LABELS "synth;lifecycle")

# A patch as the voice of a synth (issue #1479). Isolated in its own process for
# the same reason as yse_tests_synthpositioning: every case drives
# System::initOffline()/close(). initOffline() needs no audio hardware, so it
# runs in CI. The `patchervoice` suite (one voice without an engine) is part of
# yse_unit_tests.
add_test(
  NAME    yse_tests_patchervoicesynth
  COMMAND yse_tests --test-suite=patchervoicesynth
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_patchervoicesynth PROPERTIES LABELS "synth;patcher;lifecycle")

# Patches that are freed by static destructors, after main() (issue #1578). A
# process of its own: which singletons exist, and in what order they were made, is
# what it is about. A crash on the way out is the failure.
add_test(
  NAME    yse_tests_exitorder
  COMMAND yse_tests --test-suite=exitorder
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_exitorder PROPERTIES LABELS "synth;patcher;lifecycle")

# A midiOut that a static destructor frees after main() (issue #1580): a process of
# its own for the same reason. The checks run on the way out too.
if(YSE_ENABLE_MIDI_DEVICE)
  add_test(
    NAME    yse_tests_midiexitorder
    COMMAND yse_tests --test-suite=midiexitorder
    WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
  )
  set_tests_properties(yse_tests_midiexitorder PROPERTIES LABELS "midi;lifecycle")
endif()

# Instruments that are streamed from the disk (issue #1477). Isolated in its own
# process: its last cases drive System::initOffline()/close(), it holds the loader
# threads back and takes all of their streams, and it counts drop-outs. It needs no
# audio hardware, so it runs in CI, under the sanitizers too.
add_test(
  NAME    yse_tests_samplestream
  COMMAND yse_tests --test-suite=samplestream
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
# A voice that renders offline waits for the loader threads for as long as it takes,
# so a stream that never fills hangs the case. The timeout makes that a failed entry
# that names the case (issue #1579). The entry took 13 to 33 s in the CI jobs of
# 2026-12-27, sanitizers and coverage included; the slow runner tier needs up to 3x
# that (see yse_unit_tests).
set_tests_properties(yse_tests_samplestream PROPERTIES LABELS "synth;lifecycle" TIMEOUT 300)

# Synth named-bus addressing (issue #388). Publishes synth.<name>.* note /
# controller events on the global bus and observes delivery through per-note
# position handlers. Isolated in its own process for the same reason as
# yse_tests_synthhandlers: every case drives System::initOffline()/close().
# initOffline() needs no audio hardware, so it runs in CI.
add_test(
  NAME    yse_tests_synthbus
  COMMAND yse_tests --test-suite=synthbus
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_synthbus PROPERTIES LABELS "synth;lifecycle")

# C-API synth surface (issue #157). Drives the synth entirely through the flat
# C ABI under an offline engine (yse_system_init_offline), then yse_system_close().
# Isolated in its own process for the same reason as yse_tests_synthlifecycle:
# System::close() tears down process-global state (thread pools) the rest of the
# suite assumes stays up (#298). initOffline() needs no audio hardware, so it
# runs in CI.
add_test(
  NAME    yse_tests_synthcapi
  COMMAND yse_tests --test-suite=synthcapi
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_synthcapi PROPERTIES LABELS "synth;c-api;lifecycle")

# C-API instrument surface (issue #178). Drives the sampler / VA / FM instrument
# voices and their loadable assets (SFZ instrument + DX7 bank) entirely through
# the flat C ABI under an offline engine (yse_system_init_offline), then
# yse_system_close(). Isolated in its own process for the same reason as
# yse_tests_synthcapi: System::close() tears down process-global state (thread
# pools) the rest of the suite assumes stays up (#298). initOffline() needs no
# audio hardware, so it runs in CI.
add_test(
  NAME    yse_tests_instrumentcapi
  COMMAND yse_tests --test-suite=instrumentcapi
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_instrumentcapi PROPERTIES LABELS "synth;c-api;lifecycle")

# C-API host bus tap surface (issue #389). Drives yse_bus_tap_create /
# destroy through the flat C ABI under an offline engine, including the
# yse_system_close() tap-invalidation contract. Isolated in its own process
# for the same reason as yse_tests_synthcapi: System::close() tears down
# process-global state (thread pools, named bus) the rest of the suite
# assumes stays up (#298). initOffline() needs no audio hardware, so it runs
# in CI.
add_test(
  NAME    yse_tests_buscapi
  COMMAND yse_tests --test-suite=buscapi
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_buscapi PROPERTIES LABELS "system;c-api;lifecycle")

# C-API device / reverb / log / listener / buffer-io surface (issue #417).
# Drives the five previously untested c_api translation units through the flat
# C ABI under an offline engine. Isolated in its own process for three reasons
# that each apply on their own: it calls yse_system_init_offline() (process-
# global engine state), it swaps the process-global log sink while asserting on
# the callback bridge, and it installs the process-global BufferIO VFS hooks.
# initOffline() needs no audio hardware, so it runs in CI.
add_test(
  NAME    yse_tests_capisurface
  COMMAND yse_tests --test-suite=capisurface
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_capisurface PROPERTIES LABELS "system;c-api;lifecycle")

# Destructor-safe logging (issue #433) and the log sink's threading contract
# (issue #820). The first half verifies INTERNAL::EmitNoThrow absorbs a log sink
# that throws, where the plain emit() call it replaced propagated straight out
# of an implicitly-noexcept destructor. The second drives several threads
# through the sink at once and pins that a host handler is entered one call at a
# time, which is what lets an embedder keep unsynchronised state behind
# AddMessage(). Isolated in its own process because both halves swap the
# process-global log sink — one for a handler that throws on every message, the
# other for one four threads hammer; no engine session and no audio device, so
# it runs on headless CI.
add_test(
  NAME    yse_tests_logsafety
  COMMAND yse_tests --test-suite=logsafety
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_logsafety PROPERTIES LABELS internal)

# Device / audio-IO layer (issue #418). Covers the descriptor and setup
# plumbing, the PortAudio manager's error / enumeration paths, the audio
# callback's clamp + partial-block copy, and the built-in diagnostic tone.
# Everything runs against an offline engine with PortAudio deliberately never
# initialised, which is what makes the "no devices" / "no default device"
# branches deterministic — so it needs no audio hardware and runs on headless
# CI. Isolated in its own process because it drives yse_system_init_offline()
# and mutates the process-global DEVICE::Manager() singleton.
#
# This entry is load-bearing in a way the other isolated entries are not, and
# issue #717 is about saying so out loud. "PortAudio never initialised" is a
# property of the *process*: Pa_Initialize runs once, on the first init() that
# opens a device, and the only call that undoes it — managerObject::terminate()
# — is private and runs from the singleton's destructor at process exit. No
# test can re-establish it; System::close() + initOffline() takes the stream
# away, which is all initOffline() promises, and leaves PortAudio up. So this
# suite and every suite that opens a device are mutually exclusive by
# construction, in both directions:
#
#   * devicelayer needs no device to be reachable, and asserts branches that
#     only exist in that state;
#   * `system` (Tests/system/test_system_active_state.cpp) needs a live stream,
#     and devicelayer's own setup legitimately closes it.
#
# Running them together is therefore not a bug to be fixed but a configuration
# that cannot hold, and this separation is the design rather than a workaround.
# Repairing the second direction was tried and measured: a helper that noticed
# the closed stream and re-opened it puts a live PortAudio callback thread back
# into a process whose unit suites drive Manager().update() from the test
# thread, and the unfiltered run then aborts on lfQueue's reentrancy assertion
# instead of failing three checks (see Tests/support/null_device.hpp).
#
# It is stated in the code too, once per direction: each suite carries a
# contract case — "devicelayer: the suite has a process with no reachable audio
# device" and "system: the live-device cases have a stream delivering audio" —
# which fails, deliberately and by name, in any process that violates it, while
# the cases depending on it skip with a message. Folding either suite in with
# the other would trip those rather than pass silently.
add_test(
  NAME    yse_tests_devicelayer
  COMMAND yse_tests --test-suite=devicelayer
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_devicelayer PROPERTIES LABELS "system;audio-io;lifecycle")

# Offline-session device contract (issue #719). The mirror image of the entry
# above, and isolated for the mirror-image reason: `devicelayer` needs a process
# where PortAudio has never been initialised, this one needs a process where it
# has. Both facts are properties of the process — Pa_Initialize runs once and
# managerObject::terminate() is private and destructor-only — so neither suite
# can establish its own, and the two must never share a binary run.
#
# The suite brings PortAudio up itself with one ordinary init()/pause()/close()
# session, then asserts what a *subsequent* initOffline() session may not
# acquire: System().resume() and the autoReconnect watchdog must not open the
# real default output device on it, while System().openDevice() deliberately
# may. It therefore needs real audio hardware; on headless CI every case skips
# with a message, because a device that is not reachable cannot be wrongly
# opened and there is nothing to stand in for it. The exception is the #973
# case, which asserts that init() fails, and tears down, when no device opens —
# headless CI is exactly where that branch runs.
#
# It also drives System::init()/close() cycles, which on its own is enough to
# keep it out of the shared yse_unit_tests process (#298 lineage).
add_test(
  NAME    yse_tests_offlinesession
  COMMAND yse_tests --test-suite=offlinesession
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_offlinesession PROPERTIES LABELS "system;audio-io;lifecycle")

# Device enumeration without opening a stream (issue #1026). Needs a process
# where PortAudio has never been initialised, because its first case asserts
# that System().refreshDevices() is what starts it — the same cold-process
# requirement as `devicelayer`, so the two cannot share a run either (this
# suite leaves PortAudio up). It also drives System::init()/close() cycles.
# The cases that open a device skip with a message where none opens; the
# enumeration and C API cases hold on any host.
add_test(
  NAME    yse_tests_devicerefresh
  COMMAND yse_tests --test-suite=devicerefresh
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_devicerefresh PROPERTIES LABELS "system;audio-io;lifecycle")

# Low-coverage C-API surface (issue #568, follow-up to #417). Covers the eight
# c_api translation units that #566 left below ~50%: yse_dsp.cpp,
# yse_dsp_modules.cpp, yse_music.cpp, yse_midi.cpp, yse_patcher.cpp,
# yse_system.cpp, yse_channel.cpp and yse_sound.cpp. The cases live in five TUs
# under the subsystem directories they mirror but share one suite name so they
# also share one offline engine session (Tests/support/capilowcov_offline.hpp).
# Isolated in its own process for the same reason as yse_tests_capisurface: it
# drives yse_system_init_offline() and mutates process-global engine state.
# initOffline() needs no audio hardware, so it runs on headless CI.
add_test(
  NAME    yse_tests_capilowcov
  COMMAND yse_tests --test-suite=capilowcov
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_capilowcov PROPERTIES LABELS "system;c-api;lifecycle" TIMEOUT 300)

# Teardown half of the same surface: yse_system_close_current_device() followed
# by yse_system_close(). Split off from yse_tests_capilowcov rather than ordered
# last inside it, because closing the device / the pools would pull the ground
# out from under every other case sharing that process (#298 lineage).
add_test(
  NAME    yse_tests_capilowcovlife
  COMMAND yse_tests --test-suite=capilowcovlife
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_capilowcovlife PROPERTIES LABELS "system;c-api;lifecycle")

# Interleaving gate for the close()-driving suites (issue #715).
#
# Every entry above isolates one suite because it drives System::close(). What
# nothing checked is what happens when two of them meet, and the arrangement
# makes that possible even though each has its own entry: doctest orders test
# *cases* by file, not by suite, and `capilowcov` is deliberately spread over
# five translation units under the subsystem directories it mirrors. Those files
# are not contiguous, so in any process that runs more than this suite, other
# suites execute in the gaps — `buscapi` (system/test_c_api_bus.cpp) sorts
# directly before capilowcov's last TU (system/test_c_api_lowcov.cpp).
#
# Its yse_system_close() pulled the session out from under the rest of
# capilowcov, whose one-shot bootstrap could not notice, and the remaining cases
# ran on into a torn-down engine: the access violation #715 reports, ~168 s into
# the unfiltered run. Two defects met there — the latched bootstrap
# (Tests/support/capilowcov_offline.hpp) and an engine one, the underwater
# effect's reverb zone never being rebuilt after a close (issue #715, covered
# on its own by yse_tests_lifecycle).
#
# This runs that trio in one process. It does not replace the isolated entries
# above — they stay, and stay required — it pins the one interleaving known to
# have been broken so a regression fails here rather than only in an
# unsupported bare run.
add_test(
  NAME    yse_tests_close_interleaving
  COMMAND yse_tests --test-suite=buscapi,capilowcov,capilowcovlife
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_close_interleaving PROPERTIES
  LABELS "system;c-api;lifecycle"
  TIMEOUT 300
)

add_test(
  NAME    yse_tests_midi
  COMMAND yse_tests --test-suite=midi
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_midi PROPERTIES LABELS midi)

# End-to-end MIDI -> synth routing (issue #155). Isolated in its own process for
# the same reason as yse_tests_synthlifecycle: it drives System::close() and
# constructs the synth + sound managers, whose static teardown must not leak
# into other suites (issue #298). Uses initOffline(), so it runs in CI.
add_test(
  NAME    yse_tests_midisynth
  COMMAND yse_tests --test-suite=midisynth
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_midisynth PROPERTIES LABELS "midi;synth;lifecycle")

# Synth & effects demo scenes (issue #180). Isolated in its own process for the
# same reason as yse_tests_midisynth: it drives System::initOffline()/close() and
# builds the synth + channel managers, whose static teardown must not leak into
# other suites (issue #298). Loads the bundled content pack (skips gracefully if
# absent) and uses initOffline(), so it runs in CI.
add_test(
  NAME    yse_tests_synthdemos
  COMMAND yse_tests --test-suite=synthdemos
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_synthdemos PROPERTIES LABELS "synth;infra;lifecycle")

add_test(
  NAME    yse_tests_music
  COMMAND yse_tests --test-suite=music
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_music PROPERTIES LABELS music)

# End-to-end generative-player -> synth routing (issue #156). Isolated in its own
# process for the same reason as yse_tests_midisynth: it drives System::close()
# and constructs the synth + sound managers, whose static teardown must not leak
# into other suites (issue #298). Uses initOffline(), so it runs in CI.
add_test(
  NAME    yse_tests_playersynth
  COMMAND yse_tests --test-suite=playersynth
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_playersynth PROPERTIES LABELS "music;synth;lifecycle")

# C-API generative-player surface (issue #268). Drives the player create -> play
# path entirely through the flat C ABI under an offline engine, then
# yse_system_close(). Isolated in its own process for the same reason as
# yse_tests_synthcapi / yse_tests_playersynth: System::close() tears down
# process-global state (thread pools) the rest of the suite assumes stays up
# (#298). initOffline() needs no audio hardware, so it runs in CI.
add_test(
  NAME    yse_tests_playercapi
  COMMAND yse_tests --test-suite=playercapi
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_playercapi PROPERTIES LABELS "music;synth;c-api;lifecycle")

add_test(
  NAME    yse_tests_listener
  COMMAND yse_tests --test-suite=listener
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_listener PROPERTIES LABELS listener)

add_test(
  NAME    yse_tests_io
  COMMAND yse_tests --test-suite=io
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_io PROPERTIES LABELS io)

add_test(
  NAME    yse_tests_system
  COMMAND yse_tests --test-suite=system
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_system PROPERTIES LABELS system)

# Embedded-CPython runtime suite (issue #124). Only present when the option is
# ON; otherwise the suite has no test cases and registering it would fail.
if(YSE_ENABLE_PYTHON)
  add_test(
    NAME    yse_tests_python
    COMMAND yse_tests --test-suite=python
    WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
  )
  set_tests_properties(yse_tests_python PROPERTIES LABELS python)
endif()

# Concurrency stress tests for the SOUND/CHANNEL/REVERB managers.  These live
# in the sound/channel/reverb test suites but each test case name starts with
# "<sub> concurrency:" so doctest can filter by name.  Run via
# `ctest -L concurrency` or `yse_tests --test-case="* concurrency: *"`.
add_test(
  NAME    yse_tests_concurrency
  COMMAND yse_tests "--test-case=* concurrency: *"
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_concurrency PROPERTIES LABELS concurrency)

# Send/return offline-render + threading gate (issue #165). Runs under an
# offline engine (no audio device), so it executes on headless CI and under the
# TSan/ASan sanitizer legs — the `tests-tsan` / `tests-asan` presets include
# this entry by name (see CMakePresets.json). Isolated in its own process
# because it drives System::initOffline(); shares the `concurrency` label with
# the other stress suites.
add_test(
  NAME    yse_tests_sendstress
  COMMAND yse_tests --test-suite=sendstress --duration=true
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_sendstress PROPERTIES LABELS "channel;concurrency" TIMEOUT 300)

# C-API channel-DSP, effect-module, and send/return surface (issue #166). Drives
# the channel insert + send-to-plate-return graph entirely through the flat C
# ABI under an offline engine (yse_system_init_offline), so it runs on headless
# CI. Isolated in its own process for the same reason as yse_tests_sendstress:
# it drives process-global engine state via init_offline().
add_test(
  NAME    yse_tests_channelcapi
  COMMAND yse_tests --test-suite=channelcapi
  WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
set_tests_properties(yse_tests_channelcapi PROPERTIES LABELS "channel;c-api" TIMEOUT 300)
endif()  # NOT ANDROID — close the CTest registration block

if(ANDROID)
  # The APK's android_main() extracts assets/fixtures/ into the NativeActivity's
  # internal data path; tests then load files from here via the existing macro.
  # The path is deterministic for a given applicationId — keep this in sync with
  # the namespace set in Tests/Android/app/build.gradle.kts.
  target_compile_definitions(yse_tests PRIVATE
    "YSE_TEST_FIXTURES_DIR=\"/data/user/0/net.attrx.yse.tests/files/fixtures\""
  )
else()
  target_compile_definitions(yse_tests PRIVATE
    "YSE_TEST_FIXTURES_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}/support/fixtures\""
  )
endif()

# Content-pack smoke test (issue #179): point the test at the pack root. The
# test skips gracefully when the directory or an individual asset is absent, so
# on Android (where this host path does not exist on-device) it is a no-op.
target_compile_definitions(yse_tests PRIVATE
  "YSE_CONTENT_PACK_DIR=\"${YSE_CONTENT_PACK_DIR}\""
)

if(NOT ANDROID)
  # Real-device suite. Not DISABLED (since 948e1c77): it runs in the default
  # ctest set, and its device-dependent cases return early when no audio
  # device opens, so it passes headless. `ctest -L integration` runs it alone.
  add_test(
    NAME    yse_tests_integration
    COMMAND yse_tests --test-suite=integration
    WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
  )
  set_tests_properties(yse_tests_integration PROPERTIES LABELS integration)

  # Content-pack smoke test (issue #179). Offline file loads only (no device,
  # no engine init), so it runs on headless CI in its own suite.
  add_test(
    NAME    yse_tests_contentpack
    COMMAND yse_tests --test-suite=contentpack
    WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
  )
  set_tests_properties(yse_tests_contentpack PROPERTIES LABELS "contentpack;infra")

  # libyse.so keeps a statically linked RtMidi's symbols local (#1420): its
  # dynamic symbol table holds none, so libyse's calls into RtMidi.h's inline
  # members bind to its own copies (cmake/YseRtMidiLocal.map). Same condition
  # as the link options in YseEngine/CMakeLists.txt.
  if(YSE_ENABLE_MIDI_DEVICE AND YSE_STATIC_RTMIDI AND NOT WIN32)
    add_test(
      NAME    yse_rtmidi_local
      COMMAND bash "${CMAKE_SOURCE_DIR}/tools/ci-linux/check_rtmidi_local.sh"
              "$<TARGET_FILE:yse>"
    )
    set_tests_properties(yse_rtmidi_local PROPERTIES LABELS "midi;infra")
  endif()

  # Recreated MIDI ports on RtMidi's JACK backend (#1433), against a
  # private PipeWire daemon. Skipped where there is no PipeWire JACK. Not under
  # a sanitizer, whose runtime has to load before the library preloaded here.
  if(YSE_ENABLE_MIDI_DEVICE AND TARGET PkgConfig::YseJack
     AND NOT CMAKE_CXX_FLAGS MATCHES "-fsanitize")
    add_library(yse_alsa_without_ports MODULE support/alsa_without_ports.cpp)
    add_test(
      NAME    yse_midi_on_jack
      COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/support/run_midi_on_jack.sh"
              "$<TARGET_FILE:yse_tests>" "$<TARGET_FILE:yse_alsa_without_ports>"
    )
    set_tests_properties(yse_midi_on_jack PROPERTIES
      LABELS midi SKIP_RETURN_CODE 77 TIMEOUT 120)
  endif()

  # Scratch files stay in a folder of the test process's own, and that folder is
  # gone after the run (#1505, support/temp_root_check.cmake).
  add_test(
    NAME    yse_tests_temp_root
    COMMAND "${CMAKE_COMMAND}"
            "-DTESTS_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
            "-DYSE_TESTS=$<TARGET_FILE:yse_tests>"
            "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/temp_root"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/support/temp_root_check.cmake"
    WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
  )
  set_tests_properties(yse_tests_temp_root PROPERTIES LABELS tests TIMEOUT 90)

  # Checks the block below end to end: it times a case out under
  # yse_unit_tests' signal settings and needs the log to name it, and it fails
  # if any entry here lacks those settings (support/timeout_report_check.cmake).
  # Not under TSan: its runtime holds an asynchronous signal until the thread it
  # landed on next enters an intercepted call, and a render worker parked in a
  # raw futex syscall never does, so the SIGTERM can sit there until ctest's
  # SIGKILL. When it does reach the main thread, TSan reports doctest's handler
  # for allocating. A timed-out TSan entry is still killed, only unnamed.
  if(UNIX AND CMAKE_VERSION VERSION_GREATER_EQUAL 3.27
     AND NOT CMAKE_CXX_FLAGS MATCHES "-fsanitize=thread")
    add_test(
      NAME    yse_tests_timeout_report
      COMMAND "${CMAKE_COMMAND}"
              "-DCTEST=${CMAKE_CTEST_COMMAND}"
              "-DTESTS_DIR=${CMAKE_CURRENT_BINARY_DIR}"
              "-DYSE_TESTS=$<TARGET_FILE:yse_tests>"
              "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/timeout_report"
              -P "${CMAKE_CURRENT_SOURCE_DIR}/support/timeout_report_check.cmake"
    )
    set_tests_properties(yse_tests_timeout_report PROPERTIES LABELS tests TIMEOUT 150)
  endif()

  # A timed-out entry names the case it was in (issue #1327). On a timeout ctest
  # sends SIGKILL by default, and whatever stdout still held is lost: the test
  # binary's output is a pipe, so it is block-buffered, and the log ends
  # wherever the last full buffer did. #1327 read such a cut-off log as a hang
  # in the case whose header happened to be last. SIGTERM first lets doctest's
  # signal handler report "test case CRASHED: SIGTERM" under the running case
  # and flush; ctest still SIGKILLs after the grace period if that handler does
  # not return. POSIX only (ctest has no signals on Windows); a ctest older than
  # 3.27 ignores both properties, which is why the check above needs 3.27.
  if(UNIX)
    get_property(_yse_ctest_entries DIRECTORY PROPERTY TESTS)
    set_tests_properties(${_yse_ctest_entries} PROPERTIES
      TIMEOUT_SIGNAL_NAME SIGTERM
      TIMEOUT_SIGNAL_GRACE_PERIOD 10)
  endif()
endif()

# Patcher test TUs include pObject.h and concrete node headers that use the
# same unused-parameter / json.hpp pragma suppressions applied to patcher
# source files in YseEngine/CMakeLists.txt.

if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  set(_patcher_test_suppress "-Wno-unused-parameter -Wno-deprecated-literal-operator -Wno-tautological-overlap-compare")
else()
  set(_patcher_test_suppress "-Wno-unused-parameter")
endif()
set_source_files_properties(
  patcher/test_graph.cpp
  patcher/test_nodes.cpp
  patcher/test_patcher_math.cpp
  patcher/test_patcher_compare.cpp
  patcher/test_patcher_bitwise.cpp
  patcher/test_patcher_arithmetic_ops.cpp
  patcher/test_patcher_elementary_math.cpp
  patcher/test_patcher_trig.cpp
  patcher/test_patcher_unit_conversions.cpp
  patcher/test_patcher_drunk.cpp
  patcher/test_patcher_urn.cpp
  patcher/test_patcher_decide.cpp
  patcher/test_patcher_prob.cpp
  patcher/test_patcher_affix.cpp
  patcher/test_patcher_sprintf.cpp
  patcher/test_patcher_substitute.cpp
  patcher/test_patcher_symbol.cpp
  patcher/test_patcher_combine.cpp
  patcher/test_patcher_spell.cpp
  patcher/test_patcher_case.cpp
  patcher/test_patcher_coll.cpp
  patcher/test_patcher_dict.cpp
  patcher/test_patcher_dict_compare.cpp
  patcher/test_patcher_dict_deserialize.cpp
  patcher/test_patcher_dict_group.cpp
  patcher/test_patcher_dict_iter.cpp
  patcher/test_patcher_dict_join.cpp
  patcher/test_patcher_dict_pack.cpp
  patcher/test_patcher_dict_print.cpp
  patcher/test_patcher_dict_route.cpp
  patcher/test_patcher_dict_serialize.cpp
  patcher/test_patcher_dict_slice.cpp
  patcher/test_patcher_dict_strip.cpp
  patcher/test_patcher_dict_unpack.cpp
  patcher/test_patcher_array.cpp
  patcher/test_patcher_array_at.cpp
  patcher/test_patcher_array_length.cpp
  patcher/test_patcher_array_ends.cpp
  patcher/test_patcher_array_position.cpp
  patcher/test_patcher_array_find.cpp
  patcher/test_patcher_array_indexmap.cpp
  patcher/test_patcher_array_permute.cpp
  patcher/test_patcher_array_sort.cpp
  patcher/test_patcher_array_stats.cpp
  patcher/test_patcher_array_slice.cpp
  patcher/test_patcher_array_setops.cpp
  patcher/test_patcher_array_concat.cpp
  patcher/test_patcher_array_fill.cpp
  patcher/test_patcher_array_flatten.cpp
  patcher/test_patcher_array_convert.cpp
  patcher/test_patcher_array_deserialize.cpp
  patcher/test_patcher_array_iter.cpp
  patcher/test_patcher_array_expr.cpp
  patcher/test_patcher_array_compare.cpp
  patcher/test_patcher_array_group.cpp
  patcher/test_patcher_array_replace.cpp
  patcher/test_patcher_array_regexp.cpp
  patcher/test_patcher_array_routepass.cpp
  patcher/test_patcher_array_random.cpp
  patcher/test_patcher_array_stream.cpp
  patcher/test_patcher_array_thin.cpp
  patcher/test_patcher_array_tuplewise.cpp
  patcher/test_patcher_array_wrap.cpp
  patcher/test_patcher_bag.cpp
  patcher/test_patcher_capture.cpp
  patcher/test_patcher_funbuff.cpp
  patcher/test_patcher_table.cpp
  patcher/test_patcher_textfile.cpp
  patcher/test_patcher_qlist.cpp
  patcher/test_patcher_mtr.cpp
  patcher/test_patcher_seq.cpp
  patcher/test_patcher_file_io.cpp
  patcher/test_patcher_delay.cpp
  patcher/test_patcher_pipe.cpp
  patcher/test_patcher_ratelimit.cpp
  patcher/test_patcher_thresh.cpp
  patcher/test_patcher_line.cpp
  patcher/test_patcher_bline.cpp
  patcher/test_patcher_charcode.cpp
  patcher/test_patcher_anal.cpp
  patcher/test_patcher_histo.cpp
  patcher/test_patcher_mean.cpp
  patcher/test_patcher_accum.cpp
  patcher/test_patcher_extremum.cpp
  patcher/test_patcher_running_extremum.cpp
  patcher/test_patcher_param.cpp
  patcher/test_patcher_past.cpp
  patcher/test_patcher_change.cpp
  patcher/test_patcher_togedge.cpp
  patcher/test_patcher_scale.cpp
  patcher/test_patcher_zmap.cpp
  patcher/test_patcher_clip.cpp
  patcher/test_patcher_pong.cpp
  patcher/test_patcher_split.cpp
  patcher/test_patcher_sel.cpp
  patcher/test_patcher_trigger.cpp
  patcher/test_patcher_bangbang.cpp
  patcher/test_patcher_onebang.cpp
  patcher/test_patcher_next.cpp
  patcher/test_patcher_match.cpp
  patcher/test_patcher_uzi.cpp
  patcher/test_patcher_bondo.cpp
  patcher/test_patcher_buddy.cpp
  patcher/test_patcher_swap.cpp
  patcher/test_patcher_phasor.cpp
  patcher/test_patcher_signal_cycle.cpp
  patcher/test_patcher_signal_pink.cpp
  patcher/test_patcher_signal_rand.cpp
  patcher/test_patcher_signal_bl_oscillators.cpp
  patcher/test_patcher_signal_click.cpp
  patcher/test_patcher_signal_kink.cpp
  patcher/test_patcher_signal_oscbank.cpp
  patcher/test_patcher_signal_phase_shapes.cpp
  patcher/test_patcher_signal_count.cpp
  patcher/test_patcher_signal_techno.cpp
  patcher/test_patcher_signal_updown.cpp
  patcher/test_patcher_signal_shape.cpp
  patcher/test_patcher_signal_ramp.cpp
  patcher/test_patcher_signal_rate.cpp
  patcher/test_patcher_signal_subdiv.cpp
  patcher/test_patcher_signal_stepcounter.cpp
  patcher/test_patcher_signal_stepdiv.cpp
  patcher/test_patcher_signal_stepfun.cpp
  patcher/test_patcher_signal_swing.cpp
  patcher/test_patcher_signal_twist.cpp
  patcher/test_patcher_signal_what.cpp
  patcher/test_patcher_signal_where.cpp
  patcher/test_patcher_signal_sah.cpp
  patcher/test_patcher_signal_sash.cpp
  patcher/test_patcher_signal_stash.cpp
  patcher/test_patcher_signal_snowfall.cpp
  patcher/test_patcher_signal_train.cpp
  patcher/test_patcher_signal_adsr.cpp
  patcher/test_patcher_signal_curve.cpp
  patcher/test_patcher_signal_line.cpp
  patcher/test_patcher_signal_zigzag.cpp
  patcher/test_patcher_signal_seq.cpp
  patcher/test_patcher_signal_string.cpp
  patcher/test_patcher_signal_modal.cpp
  patcher/test_patcher_signal_reed.cpp
  patcher/test_patcher_signal_drums.cpp
  patcher/test_patcher_signal_onepole.cpp
  patcher/test_patcher_signal_lores.cpp
  patcher/test_patcher_signal_reson.cpp
  patcher/test_patcher_signal_svf.cpp
  patcher/test_patcher_signal_vafilter.cpp
  patcher/test_patcher_signal_biquad.cpp
  patcher/test_patcher_signal_allpass.cpp
  patcher/test_patcher_signal_comb.cpp
  patcher/test_patcher_signal_delay.cpp
  patcher/test_patcher_signal_cascade.cpp
  patcher/test_patcher_filter_accepts.cpp
  patcher/test_patcher_signal_filtercoeff.cpp
  patcher/test_patcher_signal_cross.cpp
  patcher/test_patcher_signal_fffb.cpp
  patcher/test_patcher_signal_hilbert.cpp
  patcher/test_patcher_signal_freqshift.cpp
  patcher/test_patcher_signal_phaseshift.cpp
  patcher/test_patcher_signal_slide.cpp
  patcher/test_patcher_signal_rampsmooth.cpp
  patcher/test_patcher_signal_gate_selector.cpp
  patcher/test_patcher_signal_matrix.cpp
  patcher/test_patcher_signal_typeroute.cpp
  patcher/test_patcher_signal_send_receive.cpp
  patcher/test_patcher_signal_fft.cpp
  patcher/test_patcher_pfft.cpp
  patcher/test_patcher_signal_vectral.cpp
  patcher/test_patcher_frame_delta.cpp
  patcher/test_patcher_frame_average.cpp
  patcher/test_patcher_frame_list.cpp
  patcher/test_patcher_gizmo.cpp
  patcher/test_patcher_fbinshift.cpp
  patcher/test_patcher_pitchshift.cpp
  patcher/test_patcher_retune.cpp
  patcher/test_patcher_signal_deltaclip.cpp
  patcher/test_patcher_filterdesign.cpp
  patcher/test_patcher_filtergraph.cpp
  patcher/test_patcher_zplane.cpp
  patcher/test_patcher_reverse_modulo.cpp
  patcher/test_patcher_plusequals.cpp
  patcher/test_patcher_signal_delta.cpp
  patcher/test_patcher_signal_degrade.cpp
  patcher/test_patcher_signal_downsamp.cpp
  patcher/test_patcher_signal_overdrive.cpp
  patcher/test_patcher_signal_saturate.cpp
  patcher/test_patcher_signal_wavetable.cpp
  patcher/test_patcher_signal_pong.cpp
  patcher/test_patcher_signal_scale.cpp
  patcher/test_patcher_signal_normalize.cpp
  patcher/test_patcher_signal_limiters.cpp
  patcher/test_patcher_signal_comp.cpp
  patcher/test_patcher_signal_multiband.cpp
  patcher/test_patcher_signal_gain.cpp
  patcher/test_patcher_signal_change.cpp
  patcher/test_patcher_signal_edge.cpp
  patcher/test_patcher_signal_thresh.cpp
  patcher/test_patcher_signal_spike.cpp
  patcher/test_patcher_signal_zerox.cpp
  patcher/test_patcher_signal_peakamp.cpp
  patcher/test_patcher_signal_average.cpp
  patcher/test_patcher_signal_avg.cpp
  patcher/test_patcher_signal_minmax.cpp
  patcher/test_patcher_signal_loudness.cpp
  patcher/test_patcher_signal_meters.cpp
  patcher/test_patcher_signal_number.cpp
  patcher/test_patcher_signal_fzero.cpp
  patcher/test_patcher_signal_capture.cpp
  patcher/test_patcher_signal_compare.cpp
  patcher/test_patcher_signal_trig.cpp
  patcher/test_patcher_signal_math.cpp
  patcher/test_patcher_signal_bitwise.cpp
  patcher/test_patcher_signal_convert.cpp
  patcher/test_patcher_signal_polar.cpp
  patcher/test_patcher_signal_arithmetic.cpp
  patcher/test_patcher_signal_sig.cpp
  patcher/test_patcher_signal_loops.cpp
  patcher/test_patcher_tapin_tapout.cpp
  patcher/test_patcher_buffer.cpp
  patcher/test_patcher_shared_names.cpp
  patcher/test_patcher_info.cpp
  patcher/test_patcher_stretch.cpp
  patcher/test_patcher_sfinfo.cpp
  patcher/test_patcher_peek_poke.cpp
  patcher/test_patcher_index.cpp
  patcher/test_patcher_signal_table.cpp
  patcher/test_patcher_lookup.cpp
  patcher/test_patcher_wave.cpp
  patcher/test_patcher_buffir.cpp
  patcher/test_patcher_stutter.cpp
  patcher/test_patcher_record.cpp
  patcher/test_patcher_play.cpp
  patcher/test_patcher_groove.cpp
  patcher/test_patcher_grains.cpp
  patcher/test_patcher_phasegroove.cpp
  patcher/test_patcher_snapshot.cpp
  patcher/test_patcher_armed_outlets.cpp
  patcher/test_patcher_cycle.cpp
  patcher/test_patcher_bucket.cpp
  patcher/test_patcher_spray.cpp
  patcher/test_patcher_pack.cpp
  patcher/test_patcher_pak.cpp
  patcher/test_patcher_unpack.cpp
  patcher/test_patcher_zl.cpp
  patcher/test_patcher_join.cpp
  patcher/test_patcher_unjoin.cpp
  patcher/test_patcher_iter.cpp
  patcher/test_patcher_listfunnel.cpp
  patcher/test_patcher_forward.cpp
  patcher/test_patcher_funnel.cpp
  patcher/test_patcher_decode.cpp
  patcher/test_patcher_router.cpp
  patcher/test_patcher_matrix.cpp
  patcher/test_patcher_routepass.cpp
  patcher/test_patcher_route.cpp
  patcher/test_patcher_value.cpp
  patcher/test_message_scheduler.cpp
  patcher/test_patcher_clock_bridge.cpp
  patcher/test_patcher_signal_clock.cpp
  patcher/test_patcher_transport.cpp
  patcher/test_patcher_setclock.cpp
  patcher/test_patcher_host_owned_clock.cpp
  patcher/test_patcher_when.cpp
  patcher/test_patcher_translate.cpp
  patcher/test_patcher_timepoint.cpp
  patcher/test_patcher_tempo.cpp
  patcher/test_patcher_clocker.cpp
  patcher/test_patcher_collisions.cpp
  patcher/test_patcher_either_order.cpp
  patcher/test_patcher_note_pairs.cpp
  patcher/test_patcher_midi_senders.cpp
  patcher/test_patcher_number_objects.cpp
  patcher/test_patcher_list_collisions.cpp
  patcher/test_patcher_text_collisions.cpp
  patcher/test_patcher_store_collisions.cpp
  patcher/test_patcher_shared_stores.cpp
  patcher/test_patcher_object_collisions.cpp
  patcher/test_patcher_carried_notes.cpp
  patcher/test_patcher_two_inlets.cpp
  patcher/test_patcher_waiting_places.cpp
  patcher/test_patcher_mixed_objects.cpp
  patcher/test_patcher_timer.cpp
  patcher/test_patcher_slide.cpp
  patcher/test_patcher_expr.cpp
  patcher/test_patcher_vexpr.cpp
  patcher/test_patcher_if.cpp
  patcher/test_patcher_regexp.cpp
  patcher/test_patcher_linedrive.cpp
  patcher/test_patcher_midiin.cpp
  patcher/test_patcher_midicodec.cpp
  patcher/test_patcher_midiout.cpp
  patcher/test_patcher_sysex.cpp
  patcher/test_patcher_bendout.cpp
  patcher/test_patcher_polypressure.cpp
  patcher/test_patcher_xmidi.cpp
  patcher/test_patcher_rpn.cpp
  patcher/test_patcher_mpe.cpp
  patcher/test_patcher_midiinfo.cpp
  patcher/test_patcher_midiflush.cpp
  patcher/test_patcher_makenote.cpp
  patcher/test_patcher_stripnote.cpp
  patcher/test_patcher_flush.cpp
  patcher/test_patcher_sustain.cpp
  patcher/test_patcher_poly.cpp
  patcher/test_patcher_borax.cpp
  patcher/test_patcher_offer.cpp
  patcher/test_patcher_dial.cpp
  patcher/test_patcher_incdec.cpp
  patcher/test_patcher_print.cpp
  patcher/test_patcher_loadbang.cpp
  patcher/test_patcher_subpatcher.cpp
  patcher/test_patcher_subpatcher_signal.cpp
  patcher/test_patcher_teardown.cpp
  patcher/test_patcher_tutorials.cpp
  patcher/test_math_wrappers.cpp
  patcher/test_dsp_objects.cpp
  patcher/test_patcher_fresh_state.cpp
  patcher/test_generic_objects.cpp
  patcher/test_gui_objects.cpp
  patcher/test_patcher_gui_protocol.cpp
  patcher/test_patcher_rslider.cpp
  patcher/test_patcher_xyslider.cpp
  patcher/test_patcher_multislider.cpp
  patcher/test_patcher_matrixctrl.cpp
  patcher/test_patcher_function.cpp
  patcher/test_patcher_kslider.cpp
  patcher/test_patcher_nslider.cpp
  patcher/test_patcher_nodes.cpp
  patcher/test_patcher_itemlist.cpp
  patcher/test_patcher_labelswitch.cpp
  patcher/test_patcher_textedit.cpp
  patcher/test_patcher_preset.cpp
  patcher/test_doc_coverage.cpp
  patcher/test_c_api_metadata.cpp
  patcher/test_patcher_bus.cpp
  patcher/test_patcher_graphstate.cpp
  patcher/test_patcher_signal_inlets.cpp
  patcher/test_patcher_setparams.cpp
  patcher/test_patcher_value_queue.cpp
  patcher/test_patcher_concurrency.cpp
  patcher/test_patcher_object_races.cpp
  patcher/test_patcher_feedback_loop.cpp
  patcher/test_patcher_adc.cpp
  patcher/test_patcher_audio_io.cpp
  patcher/test_patcher_subpatch_mute.cpp
  patcher/test_patcher_poly_voices.cpp
  patcher/test_patcher_polymidiin.cpp
  patcher/test_patcher_poly_surface.cpp
  patcher/test_patcher_dsp_status.cpp
  patcher/test_patcher_sync.cpp
  patcher/test_timerthread.cpp
  synth/test_patcher_voice.cpp
  PROPERTIES COMPILE_FLAGS "${_patcher_test_suppress}"
)

# ── C99 header gate (issue #976) ─────────────────────────────────────────────
# yse_common.h promises the public C headers to "any other C ABI client", and
# some FFI generators and embedded toolchains still default to C99. Repeating a
# typedef is only legal from C11 on, so a header that forward-declares a handle
# without its YSE_C_HANDLE_<Type> guard compiles under C11 and C++ but breaks a
# strict C99 client. Nothing else here compiles the headers as C at all — every
# test TU is C++ — so this object library compiles each public header on its
# own (included twice, to exercise the include guard) and yse_all.h, as strict
# C99 with pedantic diagnostics as errors. It is built with the test tree, so
# the Linux gcc / clang CI legs fail on a regression; nothing runs.
#
# GCC / Clang only: MSVC has no C99 mode (its C_STANDARD floor is C11).
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  file(GLOB _yse_c_public_headers CONFIGURE_DEPENDS
    "${CMAKE_SOURCE_DIR}/YseEngine/c_api/include/yse_c/*.h")
  set(_yse_c99_srcs)
  foreach(_hdr IN LISTS _yse_c_public_headers)
    get_filename_component(_name "${_hdr}" NAME_WE)
    set(_src "${CMAKE_CURRENT_BINARY_DIR}/c99_headers/${_name}_c99.c")
    file(CONFIGURE OUTPUT "${_src}" CONTENT
"/* Generated by Tests/CMakeLists.txt (issue #976) — do not edit. */
#include \"yse_c/${_name}.h\"
#include \"yse_c/${_name}.h\"
typedef int yse_c99_header_check_${_name};
" @ONLY)
    list(APPEND _yse_c99_srcs "${_src}")
  endforeach()
  add_library(yse_c99_header_check OBJECT ${_yse_c99_srcs})
  target_include_directories(yse_c99_header_check PRIVATE
    "${CMAKE_SOURCE_DIR}/YseEngine/c_api/include")
  set_target_properties(yse_c99_header_check PROPERTIES
    C_STANDARD 99
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF)
  target_compile_options(yse_c99_header_check PRIVATE
    -pedantic-errors -Wall -Wextra -Werror)
endif()
