function(raw_source path)
    set(file "${libraw_SOURCE_DIR}/src/${path}.cpp")
    list(REMOVE_ITEM raw_sources "${file}")
    set(raw_sources "${raw_sources}" PARENT_SCOPE)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${file}")
    file(READ "${file}" code)
    string(REPLACE "../../internal/" "internal/" code "${code}")
    set(code "${code}" PARENT_SCOPE)
endfunction()

function(raw_replace old new)
    string(FIND "${code}" "${old}" index)
    if(index EQUAL -1)
        message(FATAL_ERROR "LibRaw source changed at ${old}")
    endif()
    string(REPLACE "${old}" "${new}" code "${code}")
    set(code "${code}" PARENT_SCOPE)
endfunction()

function(raw_take name marker)
    string(FIND "${code}" "${marker}" end)
    if(end EQUAL -1)
        message(FATAL_ERROR "LibRaw source changed at ${marker}")
    endif()
    string(SUBSTRING "${code}" 0 ${end} section)
    string(SUBSTRING "${code}" ${end} -1 rest)
    set(${name} "${section}" PARENT_SCOPE)
    set(code "${rest}" PARENT_SCOPE)
endfunction()

function(raw_generate name)
    set(output "${CMAKE_CURRENT_BINARY_DIR}/${name}.cpp")
    if("${ARGV1}" STREQUAL "TEMPLATE")
        configure_file("libraw/${name}.cpp.in" "${output}" @ONLY)
    else()
        file(GENERATE OUTPUT "${output}" CONTENT "${code}")
    endif()
    list(APPEND raw_sources "${output}")
    set(raw_sources "${raw_sources}" PARENT_SCOPE)
endfunction()

raw_source(postprocessing/dcraw_process)
set(raw_process_transfer [=[    int rc = raw2image_ex(subtract_inline); // allocate imgdata.image and copy data!
	if (rc != LIBRAW_SUCCESS)
		return rc;]=])
raw_replace("${raw_process_transfer}" "${raw_process_transfer}
    if (imgdata.rawdata.raw_alloc && (O.cropbox[0] || O.cropbox[2] >= imgdata.rawdata.sizes.width ||
                                      O.cropbox[3] != imgdata.rawdata.sizes.height)) {
      free(imgdata.rawdata.raw_alloc);
      imgdata.rawdata.raw_alloc = nullptr;
      imgdata.rawdata.raw_image = nullptr;
      imgdata.rawdata.color3_image = nullptr;
      imgdata.rawdata.color4_image = nullptr;
      imgdata.rawdata.float_image = nullptr;
      imgdata.rawdata.float3_image = nullptr;
      imgdata.rawdata.float4_image = nullptr;
    }")
raw_generate(dcraw_process)

raw_source(decoders/decoders_dcraw)
raw_replace("len = gethuff(huff);" "len = gethuff(huff);
  if (!len)
    return 0;
  if (len > 16)
    throw LIBRAW_EXCEPTION_IO_CORRUPT;")
raw_replace("jcol, val, jidx, i, j, row" "jcol, val, row")
raw_replace("      rp = ljpeg_row(jrow, &jh);" "      RUN_CALLBACK(LIBRAW_PROGRESS_LOAD_RAW, jrow, jh.high);
      rp = ljpeg_row(jrow, &jh);")
raw_take(jpegStart "        val = curve[*rp++];
        if (cr2_slice[0])")
raw_take(discard "        if (raw_width == 3984")
raw_generate(decoders_dcraw TEMPLATE)

raw_source(decoders/decoders_libraw)
raw_replace("int  sign_mask = 1 << (len - 1);" "const int sign_mask = len ? 1 << (len - 1) : 0;")
raw_generate(decoders_libraw)

raw_source(decoders/crx)
raw_replace("break; // error" "throw LIBRAW_EXCEPTION_IO_EOF;")
raw_replace("int bitsLeft = bitStrm->bitsLeft;" "if (!bits)
    return 0;
  int bitsLeft = bitStrm->bitsLeft;")
raw_generate(crx)

raw_source(demosaic/ahd_demosaic)
raw_take(ahdStart "    int terminate_flag = 0;")
raw_take(discard "        ushort(*rgb)")
raw_take(ahdBuffers "        for (int left = 2;")
raw_generate(ahd_demosaic TEMPLATE)

raw_source(demosaic/xtrans_demosaic)
raw_replace("  for (int row = 2; row < height - 2; row++)
  {" "  for (int row = 2; row < height - 2; row++)
  {
      RUN_CALLBACK(LIBRAW_PROGRESS_INTERPOLATE, row, height);")
raw_take(xtransStart "#if defined(LIBRAW_USE_OPENMP)")
raw_take(discard "            int mrow = ")
raw_take(xtransTile "            rgb = (ushort(*)")
raw_take(discard "            if (height - top < LIBRAW_AHD_TILE + 4)")
raw_take(xtransLimits "            for (int row = MIN(top, 8);")
raw_generate(xtrans_demosaic TEMPLATE)

raw_source(decoders/fuji_compressed)
raw_replace("info->input->lock();" "const std::scoped_lock lock(fujiMutex);")
raw_replace("info->input->unlock();" "")
raw_replace("fuji_compressed_params *info_common = params;" "fuji_compressed_params *info_common = params;
  std::unique_lock lock(fujiMutex);")
raw_replace("init_fuji_block(&info, info_common, raw_offset, dsize);" "init_fuji_block(&info, info_common, raw_offset, dsize);
  lock.unlock();")
raw_replace("derror();" "{ const std::scoped_lock guard(fujiMutex); derror(); }")
raw_replace("  // release data" "  lock.lock();")
raw_replace("  for (cur_line = 0; cur_line < libraw_internal_data.unpacker_data.fuji_total_lines; cur_line++)
  {"
"  const auto& crop = imgdata.params.cropbox;
  int lines = libraw_internal_data.unpacker_data.fuji_total_lines;
  if (~crop[3])
    lines = std::min(lines, int((imgdata.sizes.top_margin + crop[1] + crop[3] + 5) / 6));
  for (cur_line = 0; cur_line < lines; cur_line++)
  {
    RUN_CALLBACK(LIBRAW_PROGRESS_LOAD_RAW, cur_line, lines);")
raw_take(fujiStart "  int cur_block;\n  const int lineStep")
raw_take(discard "void LibRaw::parse_fuji_compressed_header()")
raw_generate(fuji_compressed TEMPLATE)
