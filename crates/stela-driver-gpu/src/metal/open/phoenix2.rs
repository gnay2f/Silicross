//! Real Metal service over the hosted RADV and AIR library from gpu radv-test.
extern crate std;

use super::*;
use crate::{
    Adapter, Vendor,
    bus::pci::Address,
    metal::{
        abi::{DeviceLocation, PrimitiveTopologyClass},
        compiler::{NIR_STAGES, Service},
        native::ExportedMemory,
        pipeline::class_topology,
        vulkan::{
            DriverId, DynamicState, PhysicalDeviceType, SampleCounts, ShaderStages,
            backend::Object,
            object::{
                GraphicsPipelineInfo, LineRasterization, PipelineSource, ShaderCode, VertexInput,
            },
        },
    },
    stack::AMD,
};
use alloc::vec::Vec;
use core::{
    ffi::{CStr, c_char, c_int, c_ulong, c_void},
    num::NonZeroU64,
    ptr::NonNull,
};
use std::{
    ffi::CString,
    fs::OpenOptions,
    os::{fd::AsRawFd, unix::ffi::OsStrExt},
};
use stela_contracts::gate::MemoryRange;

unsafe extern "C" {
    fn dlopen(path: *const c_char, mode: c_int) -> *mut c_void;
    fn dlsym(handle: *mut c_void, name: *const c_char) -> *mut c_void;
    fn dlerror() -> *const c_char;
    fn ioctl(fd: c_int, request: c_ulong, ...) -> c_int;
}

/// The library stays loaded for this fixture process, including device teardown.
struct Hosted(*mut c_void);

impl Hosted {
    fn open(path: &CStr) -> Self {
        const RTLD_NOW: c_int = 2;
        const RTLD_GLOBAL: c_int = 0x100;
        // SAFETY: the library path is terminated.
        let handle = unsafe { dlopen(path.as_ptr(), RTLD_NOW | RTLD_GLOBAL) };
        assert!(
            !handle.is_null(),
            "hosted RADV did not load: {}",
            // SAFETY: dlopen failed, and the message is read at once.
            unsafe { CStr::from_ptr(dlerror()) }.to_string_lossy()
        );
        Self(handle)
    }

    fn symbol(&self, name: &CStr) -> *mut c_void {
        // SAFETY: the live library and the terminated name satisfy dlsym.
        let address = unsafe { dlsym(self.0, name.as_ptr()) };
        assert!(!address.is_null(), "hosted RADV lacks {name:?}");
        address
    }
}

struct NoGuestMemory;

impl MemoryExporter for NoGuestMemory {
    fn export(&self, _: &[MemoryRange]) -> Result<ExportedMemory, Error> {
        Err(Error::Unsupported(
            "guest memory in the hosted RADV fixture",
        ))
    }
    fn close(&self, _: ExportedMemory) {}
    fn unmap(&self, _: ExportedMemory) {}
}

/// The function at `address` as the pointer type `F`.
///
/// # Safety
///
/// `address` is a function of `F`'s signature.
unsafe fn entry_point<F: Copy>(address: *mut c_void) -> F {
    assert_eq!(
        size_of::<F>(),
        size_of::<*mut c_void>(),
        "a function pointer"
    );
    // SAFETY: as the caller promises, of a function pointer's size.
    unsafe { std::mem::transmute_copy(&address) }
}

fn service(hosted: &Hosted, physical: vk::PhysicalDevice) -> Service {
    type Options = unsafe extern "C" fn(vk::PhysicalDevice, u32) -> *const c_void;
    // SAFETY: the hook's signature (`compat/mesa/radv_nir_options.c`).
    let options: Options = unsafe { entry_point(hosted.symbol(c"stela_radv_nir_options")) };
    let mut nir_options = Vec::with_capacity(NIR_STAGES);
    for stage in 0..NIR_STAGES as u32 {
        // SAFETY: RADV's physical device of this instance.
        let pointer = unsafe { options(physical, stage) };
        nir_options.push(
            NonNull::new(pointer.cast_mut())
                .unwrap_or_else(|| panic!("RADV has no NIR options for stage {stage}")),
        );
    }
    let nir_options: [NonNull<c_void>; NIR_STAGES] = nir_options.try_into().expect("one per stage");
    macro_rules! entry {
        ($name:literal) => {{
            let address = hosted.symbol(
                CStr::from_bytes_with_nul(concat!($name, "\0").as_bytes()).expect("a name"),
            );
            // SAFETY: the compiler service's own entry point, whose
            // signature `compiler/metal_compiler.h` and `metal_abi.h` give
            // as `compiler::Service` declares it.
            unsafe { entry_point(address) }
        }};
    }
    Service {
        reflect: entry!("stela_metal_reflect"),
        reflect_bindings: entry!("stela_metal_reflect_bindings"),
        sampler_states: entry!("stela_metal_sampler_states"),
        functions: entry!("stela_metal_functions"),
        exports: entry!("stela_metal_exports"),
        stitch: entry!("stela_metal_stitch"),
        compile: entry!("stela_metal_compile_reflected"),
        tessellation_stages: entry!("stela_metal_tessellation_stages"),
        accumulate_kernel: entry!("stela_metal_accumulate_kernel"),
        select_kernel: entry!("stela_metal_select_kernel"),
        resolve_draws_kernel: entry!("stela_metal_resolve_draws_kernel"),
        resolve_dispatches_kernel: entry!("stela_metal_resolve_dispatches_kernel"),
        store_texels_kernel: entry!("stela_metal_store_texels_kernel"),
        load_texels_kernel: entry!("stela_metal_load_texels_kernel"),
        average_samples_kernel: entry!("stela_metal_average_samples_kernel"),
        decode_etc_kernel: entry!("stela_metal_decode_etc_kernel"),
        decode_pvrtc_kernel: entry!("stela_metal_decode_pvrtc_kernel"),
        reorder_blocks_kernel: entry!("stela_metal_reorder_blocks_kernel"),
        decode_astc_kernel: entry!("stela_metal_decode_astc_kernel"),
        release: entry!("stela_metal_release"),
        buffer_reads: entry!("stela_metal_buffer_reads"),
        nir_options,
    }
}

#[test]
// The dedicated RADV harness supplies the isolated DRM shim.
#[ignore = "manual: STELA_RADV_HOST_LIBRARY"]
fn opens_real_metal_on_phoenix2() {
    let path = std::env::var_os("STELA_RADV_HOST_LIBRARY").expect("the hosted fixture library");
    assert_eq!(std::env::var("AMDGPU_GPU_ID").as_deref(), Ok("phoenix2"));
    // SAFETY: a null handle searches the process's exports on Linux. The
    // marker must be present before any code opens a DRM node.
    let marker = unsafe { dlsym(core::ptr::null_mut(), c"stela_amdgpu_test_shim".as_ptr()) };
    assert!(!marker.is_null(), "the AMDGPU DRM shim is not preloaded");
    let hosted = Hosted::open(&CString::new(path.as_bytes()).unwrap());

    // The shim advertises its render node and bus in an isolated inventory.
    let address = Address::parse("0000:04:00.0").unwrap();
    let adapter = Adapter {
        address,
        vendor: Vendor::Amd,
        device: crate::amdgpu::PHOENIX2_PCI_ID,
        class: [3, 0, 0],
    };
    let stack = GpuStack::select(&adapter).unwrap();
    assert!(core::ptr::eq(stack, &AMD));
    let render = OpenOptions::new()
        .read(true)
        .write(true)
        .open("/dev/dri/renderD128")
        .unwrap();
    let mut control = |request: u32, argument: *mut c_void| {
        // SAFETY: the selected stack supplies a correctly sized ioctl record.
        unsafe { ioctl(render.as_raw_fd(), c_ulong::from(request), argument) }
    };
    let chip = (stack.kernel.chip)(&mut control).unwrap();
    assert_eq!(chip, 148);
    assert_eq!(
        stack.kernel.probed_integrated.unwrap()(&mut control),
        Some(true)
    );
    assert_eq!(
        (stack.kernel.memory_bytes)(&mut control),
        Some(8_489_234_432)
    );
    drop(render);
    let gpu = Gpu {
        stack,
        pci: PciBusInfo {
            domain: 0,
            bus: 4,
            device: 0,
            function: 0,
        },
        chip,
        attachment: Attachment {
            link: PcieLink::NONE,
            external: false,
            location_number: 0,
        },
    };
    let loader = Loader {
        // SAFETY: this is the driver's Vulkan ICD entry point.
        get_instance_proc_addr: unsafe { entry_point(hosted.symbol(c"vk_icdGetInstanceProcAddr")) },
        log: |message| std::println!("RADV: {message}"),
        relax: std::hint::spin_loop,
        submit_thread: None,
        refusals: None,
    };
    let epoch = DeviceEpoch::from_registered(NonZeroU64::MIN);
    // SAFETY: the ICD and compiler service stay loaded, and each stage uses
    // the selected physical device's NIR options.
    let mut compiler_service = None;
    let mut opened = unsafe {
        open(
            loader,
            Box::new(NoGuestMemory),
            |physical| {
                let service = service(&hosted, physical);
                compiler_service = Some(service);
                service
            },
            &gpu,
            epoch,
        )
    }
    .unwrap();
    let device = opened.device();
    let physical = device.backend().physical_device();
    assert_eq!(physical.identity.device_id, 0x15c8);
    assert_eq!(physical.identity.driver_id, DriverId::MesaRadv);
    assert_eq!(
        physical.identity.device_type,
        PhysicalDeviceType::IntegratedGpu
    );
    assert!(!physical.features.dynamic_primitive_topology_unrestricted);
    assert!(physical.features.timeline_semaphore);
    assert!(device.capabilities().has_unified_memory);
    assert_eq!(device.capabilities().location, DeviceLocation::BuiltIn);
    assert!(
        device.completion_word().is_none(),
        "RADV must use the DRM timeline"
    );
    // The no-op shim advertises opaque FD support but creates no kernel
    // syncobj descriptor. Completion must stay on the polling path.
    assert_eq!(device.take_completion(), None);
    assert_eq!(device.poll().unwrap(), 0);

    let compiler = compiler_service.unwrap();
    type Vertex = unsafe extern "C" fn(*const c_void) -> *mut c_void;
    // SAFETY: the fixture's vertex builder takes the selected RADV device's options.
    let vertex: Vertex = unsafe { entry_point(hosted.symbol(c"stela_radv_host_vertex")) };
    // SAFETY: the device and its options are still live.
    let shader = unsafe { vertex(compiler.nir_options[0].as_ptr()) };
    assert!(!shader.is_null());
    let backend = device.backend();
    for class in [
        PrimitiveTopologyClass::Point,
        PrimitiveTopologyClass::Line,
        PrimitiveTopologyClass::Triangle,
    ] {
        let pipeline = backend
            .create_graphics_pipeline(&GraphicsPipelineInfo {
                stages: alloc::vec![(ShaderStages::VERTEX, ShaderCode(shader as usize as u64))],
                vertex_input: VertexInput::default(),
                topology: class_topology(class),
                patch_control_points: 0,
                samples: SampleCounts::C1,
                alpha_to_coverage: false,
                alpha_to_one: false,
                line_rasterization: LineRasterization::Default,
                color_formats: Vec::new(),
                depth_format: None,
                stencil_format: None,
                color_blend: Vec::new(),
                dynamic_states: alloc::vec![DynamicState::PrimitiveTopology],
                source: PipelineSource::Compiled,
                indirect_bindable: false,
            })
            .unwrap();
        backend.destroy(Object::Pipeline(pipeline));
    }
    // SAFETY: every created pipeline took its own NIR and has been destroyed.
    unsafe { (compiler.release)(shader) };
    std::println!("RADV created point, line and triangle graphics pipelines through ACO");
    std::println!(
        "Metal device: {} with unified memory",
        device.capabilities().architecture
    );
    drop(opened);
}
