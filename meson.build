project(
  'K7sEngine',
  ['c', 'cpp'],
  version: '0.1.0',
  meson_version: '>= 1.3.0',
  default_options: [
    'c_std=c23',
    'cpp_std=c++23',
    'warning_level=3',
    'default_library=shared',
  ],
)

fs = import('fs')

ort_root = get_option('ort-root')
if ort_root == ''
  ort_root = meson.project_source_root() / '.deps' / 'onnxruntime-v1.32.0'
endif
toolchain_runtime_dir = get_option('toolchain-runtime-dir')

ort_include_dir = ort_root / 'build' / 'native' / 'include'
ort_runtime_dir = ort_root / 'runtimes' / 'win-x64' / 'native'
ort_header = ort_include_dir / 'onnxruntime_c_api.h'
ort_dll = ort_runtime_dir / 'onnxruntime.dll'
ort_provider_dll = ort_runtime_dir / 'onnxruntime_providers_shared.dll'
ort_directml_dll = ort_runtime_dir / 'DirectML.dll'

if not fs.is_file(ort_header)
  error('未找到 ONNX Runtime 头文件；请先运行 scripts/fetch_onnxruntime_dml.ps1')
endif
if host_machine.system() != 'windows' or host_machine.cpu_family() != 'x86_64' or not fs.is_file(ort_dll)
  error('K7sEngine 仅支持 Windows 11 x64 与 ONNX Runtime DirectML')
endif

project_includes = include_directories('include')
ort_dependency = declare_dependency(
  compile_args: ['-I' + ort_include_dir],
)
cpp = meson.get_compiler('cpp')
c = meson.get_compiler('c')
zimg_dependency = dependency('zimg', required: true)

project_cpp_args = []
project_c_args = []
if cpp.get_id() == 'msvc'
  project_cpp_args += ['/utf-8', '/permissive-']
endif
if c.get_id() == 'msvc'
  project_c_args += ['/utf-8', '/permissive-']
endif

engine = shared_library(
  'K7sEngine',
  'src/engine.cpp',
  include_directories: project_includes,
  dependencies: [ort_dependency, zimg_dependency],
  cpp_args: project_cpp_args + ['-DK7SENGINE_BUILDING'],
  gnu_symbol_visibility: 'hidden',
  name_prefix: '',
  install: true,
)

engine_dependency = declare_dependency(
  link_with: engine,
  include_directories: project_includes,
)

libjpeg = dependency('libjpeg')
libpng = dependency('libpng')
libwebp = dependency('libwebp')

k7se = executable(
  'k7se',
  ['src/cli.cpp', 'src/image_io.cpp'],
  dependencies: [engine_dependency, libjpeg, libpng, libwebp],
  cpp_args: project_cpp_args,
  install: true,
)

contract_test = executable(
  'k7sengine_contract_test',
  'tests/contract.c',
  dependencies: engine_dependency,
  c_args: project_c_args,
)
test('k7sengine-contract', contract_test)

zimg_prefix = zimg_dependency.get_variable(pkgconfig: 'prefix')
zimg_dll = zimg_prefix / 'bin' / 'libzimg-2.dll'
if not fs.is_file(zimg_dll)
  error('未找到 zimg 运行时 DLL：' + zimg_dll)
endif

runtime_dlls = [ort_dll, ort_provider_dll, ort_directml_dll, zimg_dll]
if toolchain_runtime_dir != ''
  toolchain_runtime_names = []
  if cpp.get_id() == 'clang'
    toolchain_runtime_names += [
      'libc++.dll',
      'libunwind.dll',
      'libwinpthread-1.dll',
    ]
  elif cpp.get_id() == 'gcc'
    toolchain_runtime_names += [
      'libgcc_s_seh-1.dll',
      'libstdc++-6.dll',
      'libwinpthread-1.dll',
    ]
  else
    error('不支持的 C++ 编译器运行时：' + cpp.get_id())
  endif
  toolchain_runtime_names += [
    'libjpeg-8.dll',
    'libpng16-16.dll',
    'libwebp-7.dll',
    'libsharpyuv-0.dll',
    'zlib1.dll',
  ]
  foreach runtime_name : toolchain_runtime_names
    runtime_path = toolchain_runtime_dir / runtime_name
    if not fs.is_file(runtime_path)
      error('未找到 Clang64 运行时：' + runtime_path)
    endif
    runtime_dlls += runtime_path
  endforeach
endif

foreach runtime_dll : runtime_dlls
  configure_file(
    input: runtime_dll,
    output: fs.name(runtime_dll),
    copy: true,
  )
endforeach

install_headers(
  'include/k7sengine/k7sengine.h',
  subdir: 'k7sengine',
)
install_data(runtime_dlls, install_dir: get_option('bindir'))

