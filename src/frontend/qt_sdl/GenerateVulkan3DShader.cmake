# Script mode helper: extracts a compute shader stage and its dependencies from
# src/GPU3D_Compute_shaders.h and emits a standalone Vulkan GLSL .comp source file.
#
# Usage:
#   cmake -DINPUT=.../src/GPU3D_Compute_shaders.h -DOUTPUT=.../shader.comp
#         -DSTAGE=Rasterise -DDEFINES=Rasterise,ZBuffer,UseTexture,Decal
#         -DSCREEN_WIDTH=256 -DSCREEN_HEIGHT=192 -DMAX_WORK_TILES=12288
#         -DTILE_SIZE=8 -DCOARSE_TILE_COUNT_Y=4 -DCOARSE_TILE_AREA=32
#         -DCLEAR_COARSE_BIN_MASK_LOCAL_SIZE=64
#         -P GenerateVulkan3DShader.cmake

cmake_minimum_required(VERSION 3.16)

foreach (REQUIRED_VAR INPUT OUTPUT STAGE DEFINES
    SCREEN_WIDTH SCREEN_HEIGHT MAX_WORK_TILES TILE_SIZE
    COARSE_TILE_COUNT_Y COARSE_TILE_AREA CLEAR_COARSE_BIN_MASK_LOCAL_SIZE)
    if (NOT DEFINED ${REQUIRED_VAR} OR "${${REQUIRED_VAR}}" STREQUAL "")
        message(FATAL_ERROR "GenerateVulkan3DShader.cmake: missing required -D${REQUIRED_VAR}")
    endif()
endforeach()

file(READ "${INPUT}" HEADER_CONTENT)
# Ensure a leading newline so line-start searches match uniformly.
set(HEADER_CONTENT "\n${HEADER_CONTENT}")
string(LENGTH "${HEADER_CONTENT}" HEADER_LEN)

function(extract_shader_def NAME OUT_VAR)
    set(FOUND_POS -1)
    set(PREFIX_MATCH_LEN 0)
    foreach (DECL_PREFIX "\nconst std::string ${NAME}" "\nconst char* ${NAME}")
        set(SEARCH_POS 0)
        while (TRUE)
            string(SUBSTRING "${HEADER_CONTENT}" ${SEARCH_POS} -1 SEARCH_SLICE)
            string(FIND "${SEARCH_SLICE}" "${DECL_PREFIX}" REL_POS)
            if (REL_POS EQUAL -1)
                break()
            endif()
            math(EXPR CANDIDATE_POS "${SEARCH_POS} + ${REL_POS}")
            string(LENGTH "${DECL_PREFIX}" DECL_LEN)
            math(EXPR AFTER_NAME_POS "${CANDIDATE_POS} + ${DECL_LEN}")
            if (AFTER_NAME_POS LESS HEADER_LEN)
                string(SUBSTRING "${HEADER_CONTENT}" ${AFTER_NAME_POS} 1 NEXT_CHAR)
                if (NEXT_CHAR MATCHES "^[{= \t\r\n]$")
                    set(FOUND_POS ${AFTER_NAME_POS})
                    break()
                endif()
            endif()
            math(EXPR SEARCH_POS "${CANDIDATE_POS} + 1")
        endwhile()
        if (NOT FOUND_POS EQUAL -1)
            break()
        endif()
    endforeach()

    if (FOUND_POS EQUAL -1)
        message(FATAL_ERROR "GenerateVulkan3DShader.cmake: could not find shader definition '${NAME}' in ${INPUT}")
    endif()

    string(SUBSTRING "${HEADER_CONTENT}" ${FOUND_POS} -1 TAIL)
    string(FIND "${TAIL}" "R\"(" RAW_REL_POS)
    if (RAW_REL_POS EQUAL -1)
        message(FATAL_ERROR "GenerateVulkan3DShader.cmake: missing raw string start R\"( for '${NAME}'")
    endif()

    # Parse any concatenated buffer dependencies before R"( (e.g. PolygonBuffer + XSpanSetupBuffer +).
    string(SUBSTRING "${TAIL}" 0 ${RAW_REL_POS} EXPR_PREFIX)
    string(REGEX REPLACE "[{}= \t\r\n]+" "" EXPR_CLEAN "${EXPR_PREFIX}")

    set(ACCUM "")
    if (NOT "${EXPR_CLEAN}" STREQUAL "")
        string(REPLACE "+" ";" DEP_NAMES "${EXPR_CLEAN}")
        foreach (DEP_NAME ${DEP_NAMES})
            if (NOT "${DEP_NAME}" STREQUAL "")
                extract_shader_def("${DEP_NAME}" DEP_SRC)
                string(APPEND ACCUM "${DEP_SRC}")
            endif()
        endforeach()
    endif()

    math(EXPR BODY_START "${RAW_REL_POS} + 3")
    string(SUBSTRING "${TAIL}" ${BODY_START} -1 AFTER_RAW_OPEN)
    string(FIND "${AFTER_RAW_OPEN}" ")\"" RAW_END_POS)
    if (RAW_END_POS EQUAL -1)
        message(FATAL_ERROR "GenerateVulkan3DShader.cmake: missing raw string terminator )\" for '${NAME}'")
    endif()

    # Verify the terminator closes the C++ declaration (either )"; or )"};).
    math(EXPR AFTER_TERM_POS "${RAW_END_POS} + 2")
    string(SUBSTRING "${AFTER_RAW_OPEN}" ${AFTER_TERM_POS} 2 AFTER_TERM)
    if (NOT AFTER_TERM MATCHES "^(;|};)")
        message(FATAL_ERROR "GenerateVulkan3DShader.cmake: unexpected raw string terminator context '${AFTER_TERM}' for '${NAME}'")
    endif()

    string(SUBSTRING "${AFTER_RAW_OPEN}" 0 ${RAW_END_POS} RAW_BODY)
    string(APPEND ACCUM "${RAW_BODY}")

    set(${OUT_VAR} "${ACCUM}" PARENT_SCOPE)
endfunction()

extract_shader_def("Common" COMMON_SRC)
extract_shader_def("${STAGE}" STAGE_SRC)

# GL_KHR_vulkan_glsl predefines VULKAN (100) for both glslc and glslangValidator.
set(GLSL_OUTPUT "#version 450\n")

string(REPLACE "," ";" DEFINE_LIST "${DEFINES}")
foreach (DEF ${DEFINE_LIST})
    if (NOT "${DEF}" STREQUAL "")
        string(APPEND GLSL_OUTPUT "#define ${DEF}\n")
    endif()
endforeach()

string(APPEND GLSL_OUTPUT
    "layout (constant_id = 0) const uint ScaleFactor = 1U;\n"
    "layout (constant_id = 1) const uint MaxWorkTilesOverride = 0U;\n"
    "const uint Scale = (ScaleFactor == 8U) ? 8U : ((ScaleFactor == 4U) ? 4U : ((ScaleFactor == 2U) ? 2U : 1U));\n"
    "const int ScreenWidth = int(${SCREEN_WIDTH}U * Scale);\n"
    "const int ScreenHeight = int(${SCREEN_HEIGHT}U * Scale);\n"
    "const uint DefaultMaxWorkTiles = ${MAX_WORK_TILES}U * Scale * Scale;\n"
    "const uint RawMaxWorkTiles = (MaxWorkTilesOverride != 0U) ? MaxWorkTilesOverride : DefaultMaxWorkTiles;\n"
    "const uint MaxWorkTilesU = (RawMaxWorkTiles > 2097120U) ? 2097120U : RawMaxWorkTiles;\n"
    "const int MaxWorkTiles = int(MaxWorkTilesU);\n"
    "#define TileSize ${TILE_SIZE}\n"
    "const int CoarseTileCountY = ${COARSE_TILE_COUNT_Y};\n"
    "#define CoarseTileArea ${COARSE_TILE_AREA}\n"
    "#define ClearCoarseBinMaskLocalSize ${CLEAR_COARSE_BIN_MASK_LOCAL_SIZE}\n"
)
string(APPEND GLSL_OUTPUT "${COMMON_SRC}")
string(APPEND GLSL_OUTPUT "${STAGE_SRC}")
string(APPEND GLSL_OUTPUT "\n")

get_filename_component(OUTPUT_DIR "${OUTPUT}" DIRECTORY)
file(MAKE_DIRECTORY "${OUTPUT_DIR}")
file(WRITE "${OUTPUT}.tmp" "${GLSL_OUTPUT}")
file(RENAME "${OUTPUT}.tmp" "${OUTPUT}")
