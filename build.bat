@echo off
rem Builds GraphicsUpgrade (the 32-bit proxy d3d9.dll) with the newest Visual Studio found by vswhere.
rem Output: build\d3d9.dll and build\GraphicsUpgrade.ini. For the release package: uv run tools/package.py

setlocal
cd /d "%~dp0"

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -property installationPath`) do set "VS=%%i"
if not defined VS (
    echo Visual Studio not found.
    exit /b 1
)
set "PATH=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer;%PATH%"
call "%VS%\VC\Auxiliary\Build\vcvarsall.bat" x86 >nul || exit /b 1

if not exist build\shaders mkdir build\shaders

rem The games check d3d9.dll's file version at startup, so the proxy carries the system d3d9.dll's version numbers.
powershell -NoProfile -ExecutionPolicy Bypass -File tools\make_version_rc.ps1 || exit /b 1
rc /nologo /fo build\version.res build\version.rc || exit /b 1

rem Shaders, compiled into headers the DLL embeds.
set "FXC=fxc /nologo /O3"
%FXC% /T vs_1_1 /E VSMain /Vn g_waterVS /Fh build\shaders\water_vs.h shaders\water.hlsl >nul || exit /b 1
%FXC% /T ps_2_0 /E PSMain /Vn g_waterPS /Fh build\shaders\water_ps.h shaders\water.hlsl >nul || exit /b 1
rem The coast waves (BtS's wave shader, with an opacity over time).
%FXC% /T vs_2_0 /E VSMain /Vn g_waveVS /Fh build\shaders\wave_vs.h shaders\wave.hlsl >nul || exit /b 1
%FXC% /T ps_2_0 /E PSMain /Vn g_wavePS /Fh build\shaders\wave_ps.h shaders\wave.hlsl >nul || exit /b 1
%FXC% /T vs_3_0 /D DRAPE=1 /E VSMain /Vn g_waveDrapeVS /Fh build\shaders\wave_drape_vs.h shaders\wave.hlsl >nul || exit /b 1
%FXC% /T ps_3_0 /D DRAPE=1 /E PSMain /Vn g_waveDrapePS /Fh build\shaders\wave_drape_ps.h shaders\wave.hlsl >nul || exit /b 1
rem The culture borders over terrain finer than BtS's ([debug] TerrainVertsPerPlot; Shader Model 3).
%FXC% /T vs_3_0 /E VSMain /Vn g_borderVS /Fh build\shaders\border_vs.h shaders\border.hlsl >nul || exit /b 1
%FXC% /T ps_3_0 /E PSMain /Vn g_borderPS /Fh build\shaders\border_ps.h shaders\border.hlsl >nul || exit /b 1
rem The same water with the shoreline and shallow water (Shader Model 3).
%FXC% /T vs_3_0 /D SHORE=1 /E VSMain /Vn g_waterShoreVS /Fh build\shaders\water_shore_vs.h shaders\water.hlsl >nul || exit /b 1
%FXC% /T ps_3_0 /D SHORE=1 /E PSMain /Vn g_waterShorePS /Fh build\shaders\water_shore_ps.h shaders\water.hlsl >nul || exit /b 1
%FXC% /T vs_2_0 /E VSMain /Vn g_waterSurfaceVS /Fh build\shaders\water_surface_vs.h shaders\water_surface.hlsl >nul || exit /b 1
%FXC% /T ps_2_0 /E PSMain /Vn g_waterSurfacePS /Fh build\shaders\water_surface_ps.h shaders\water_surface.hlsl >nul || exit /b 1
%FXC% /T vs_2_0 /E VSMain /Vn g_waterShadowVS /Fh build\shaders\water_shadow_vs.h shaders\water_shadow.hlsl >nul || exit /b 1
%FXC% /T ps_2_0 /E PSMain /Vn g_waterShadowPS /Fh build\shaders\water_shadow_ps.h shaders\water_shadow.hlsl >nul || exit /b 1
%FXC% /T vs_2_0 /E VSMain /Vn g_terrainShadowVS /Fh build\shaders\terrain_shadow_vs.h shaders\terrain_shadow.hlsl >nul || exit /b 1
%FXC% /T ps_2_0 /E PSMain /Vn g_terrainShadowPS /Fh build\shaders\terrain_shadow_ps.h shaders\terrain_shadow.hlsl >nul || exit /b 1
rem The same with the blend sheet read inside its tile and the rest of the Shader Model 3 work.
%FXC% /T vs_3_0 /D SM3=1 /E VSMain /Vn g_terrainSm3VS /Fh build\shaders\terrain_sm3_vs.h shaders\terrain_shadow.hlsl >nul || exit /b 1
%FXC% /T ps_3_0 /D SM3=1 /E PSMain /Vn g_terrainSm3PS /Fh build\shaders\terrain_sm3_ps.h shaders\terrain_shadow.hlsl >nul || exit /b 1
%FXC% /T vs_2_0 /E VSFlood /Vn g_riverFloodVS /Fh build\shaders\river_flood_vs.h shaders\river_shadow.hlsl >nul || exit /b 1
%FXC% /T ps_2_0 /E PSFlood /Vn g_riverFloodPS /Fh build\shaders\river_flood_ps.h shaders\river_shadow.hlsl >nul || exit /b 1
%FXC% /T vs_2_0 /E VSRiver /Vn g_riverVS /Fh build\shaders\river_vs.h shaders\river_shadow.hlsl >nul || exit /b 1
%FXC% /T ps_2_0 /E PSRiver /Vn g_riverPS /Fh build\shaders\river_ps.h shaders\river_shadow.hlsl >nul || exit /b 1
%FXC% /T ps_2_0 /E PSMain /Vn g_shadowBlurPS /Fh build\shaders\shadow_blur_ps.h shaders\shadow_blur.hlsl >nul || exit /b 1
%FXC% /T vs_2_0 /E VSMain /Vn g_sunDepthVS /Fh build\shaders\sun_depth_vs.h shaders\sun_depth.hlsl >nul || exit /b 1
%FXC% /T ps_2_0 /E PSMain /Vn g_sunDepthPS /Fh build\shaders\sun_depth_ps.h shaders\sun_depth.hlsl >nul || exit /b 1
%FXC% /T vs_2_0 /E VSMain /Vn g_treeLitVS /Fh build\shaders\tree_lit_vs.h shaders\tree_lit.hlsl >nul || exit /b 1
%FXC% /T ps_2_0 /E PSHills /Vn g_treeHillsPS /Fh build\shaders\tree_hills_ps.h shaders\tree_lit.hlsl >nul || exit /b 1
%FXC% /T vs_3_0 /E VSMain /Vn g_hillShadowVS /Fh build\shaders\hill_shadow_vs.h shaders\hill_shadow.hlsl >nul || exit /b 1
%FXC% /T ps_3_0 /E PSMain /Vn g_hillShadowPS /Fh build\shaders\hill_shadow_ps.h shaders\hill_shadow.hlsl >nul || exit /b 1

cl /nologo /std:c++17 /O2 /MT /EHsc /W4 /DUNICODE /D_UNICODE /Isrc /Ibuild\shaders ^
   /Fobuild\ /Fdbuild\ src\*.cpp ^
   /LD /Fe:build\d3d9.dll ^
   /link /DEF:src\d3d9.def /MACHINE:X86 user32.lib shell32.lib ole32.lib windowscodecs.lib build\version.res || exit /b 1
copy /y GraphicsUpgrade.ini build\GraphicsUpgrade.ini >nul
echo Built build\d3d9.dll
