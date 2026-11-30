//! Minimal Vulkan 1.1 + `VK_OHOS_surface` 2-Pass Instanced Terminal Renderer.
//!
//! Targets Kirin 9000S/9010/9020+ (Maleoon TBDR GPU):
//! - Vulkan 1.1 core only (no Vulkan 1.3 extensions required)
//! - Dynamic `vkCreateSurfaceOHOS` lookup via `vkGetInstanceProcAddr`
//! - Single RenderPass (`LOAD_OP_CLEAR` + `STORE_OP_STORE`, no Depth/Stencil)
//! - 2-Pass Instanced Draw (`bg.frag` + `glyph.frag`) with 3-frame ring buffer
//! - `VK_PRESENT_MODE_FIFO_KHR` with dirty-flag on-demand submission

use core::ffi::{CStr, c_char, c_void};

use ash::{khr, vk};
use bytemuck::{Pod, Zeroable};
use thiserror::Error;

const VK_OHOS_SURFACE_EXTENSION_NAME: &CStr = c"VK_OHOS_surface";
const VK_STRUCTURE_TYPE_OHOS_SURFACE_CREATE_INFO: i32 = 1000685000;
const FRAMES_IN_FLIGHT: usize = 3;
/// Instance budget per frame. Must exceed the largest possible cell count
/// (240 cols x 120 rows = 28_800) plus decorations, split between the bg and
/// glyph passes, so large tablet/2in1 grids are never silently truncated.
const MAX_INSTANCES_PER_FRAME: usize = 65_536;
/// Upper bound for waiting on already-submitted GPU work before touching a
/// resource that may still be referenced by an in-flight frame. On timeout the
/// resource is kept alive (leaked) instead of being destroyed under the GPU.
const GPU_SYNC_TIMEOUT_NS: u64 = 1_000_000_000;

#[repr(C)]
struct VkSurfaceCreateInfoOhos {
    s_type: vk::StructureType,
    p_next: *const c_void,
    flags: u32,
    window: *mut c_void,
}

type PfnVkCreateSurfaceOhos = unsafe extern "system" fn(
    instance: vk::Instance,
    p_create_info: *const VkSurfaceCreateInfoOhos,
    p_allocator: *const vk::AllocationCallbacks<'_>,
    p_surface: *mut vk::SurfaceKHR,
) -> vk::Result;

/// Per-cell instance payload uploaded to the ring-buffered vertex buffer.
#[repr(C)]
#[derive(Debug, Clone, Copy, Pod, Zeroable, Default)]
pub struct CellInstance {
    pub rect: [f32; 4], // NDC x, y, w, h
    pub uv: [f32; 4],   // Atlas u0, v0, u1, v1
    pub fg: u32,        // RGBA8
    pub bg: u32,        // RGBA8
    pub flags: u32,     // Decoration / cursor bitflags
    pub _pad: u32,
}

/// Per-row instance cache used by the renderer to avoid re-shaping clean rows.
///
/// Geometry is already in NDC, so a cached row is valid as long as its source
/// row revision, the grid layout epoch and the font/atlas epoch are unchanged.
/// The render thread owns this cache; it never lives behind the UI state lock.
#[derive(Default)]
pub struct RowInstanceCache {
    rows: usize,
    layout_epoch: u64,
    row_epochs: Vec<Option<u64>>,
    bg: Vec<Vec<CellInstance>>,
    glyph: Vec<Vec<CellInstance>>,
    color_glyph: Vec<Vec<CellInstance>>,
}

impl RowInstanceCache {
    pub fn new(rows: usize, layout_epoch: u64) -> Self {
        Self {
            rows,
            layout_epoch,
            row_epochs: vec![None; rows],
            bg: vec![Vec::new(); rows],
            glyph: vec![Vec::new(); rows],
            color_glyph: vec![Vec::new(); rows],
        }
    }

    /// Resets the cache when the grid or layout epoch changed. Returns true when
    /// every row must be rebuilt.
    pub fn ensure_layout(&mut self, rows: usize, layout_epoch: u64) -> bool {
        if self.rows == rows && self.layout_epoch == layout_epoch {
            return false;
        }
        self.rows = rows;
        self.layout_epoch = layout_epoch;
        self.row_epochs.clear();
        self.row_epochs.resize(rows, None);
        self.bg.clear();
        self.bg.resize_with(rows, Vec::new);
        self.glyph.clear();
        self.glyph.resize_with(rows, Vec::new);
        self.color_glyph.clear();
        self.color_glyph.resize_with(rows, Vec::new);
        true
    }

    pub fn layout_epoch(&self) -> u64 {
        self.layout_epoch
    }

    pub fn rows(&self) -> usize {
        self.rows
    }

    pub fn row_is_cached(&self, row: usize, revision: u64) -> bool {
        self.row_epochs.get(row).copied().flatten() == Some(revision)
    }

    pub fn set_row(
        &mut self,
        row: usize,
        revision: u64,
        bg: Vec<CellInstance>,
        glyph: Vec<CellInstance>,
        color_glyph: Vec<CellInstance>,
    ) {
        if row >= self.rows {
            return;
        }
        self.row_epochs[row] = Some(revision);
        self.bg[row] = bg;
        self.glyph[row] = glyph;
        self.color_glyph[row] = color_glyph;
    }

    /// Invalidates every row, e.g. after an atlas reset or a font-metric change.
    pub fn invalidate_all(&mut self) {
        self.row_epochs.fill(None);
        for row in &mut self.bg {
            row.clear();
        }
        for row in &mut self.glyph {
            row.clear();
        }
        for row in &mut self.color_glyph {
            row.clear();
        }
    }

    /// Appends the cached rows in row-major order into flat GPU instance buffers.
    pub fn append_to(
        &self,
        bg: &mut Vec<CellInstance>,
        glyph: &mut Vec<CellInstance>,
        color_glyph: &mut Vec<CellInstance>,
    ) {
        for row in 0..self.rows {
            bg.extend_from_slice(&self.bg[row]);
            glyph.extend_from_slice(&self.glyph[row]);
            color_glyph.extend_from_slice(&self.color_glyph[row]);
        }
    }

    pub fn cached_row_count(&self) -> usize {
        self.row_epochs
            .iter()
            .filter(|epoch| epoch.is_some())
            .count()
    }
}
/// Dirty atlas region: full R8 buffer plus the (x, y, w, h) bounding box to upload.
pub type AtlasUpdate<'a> = (&'a [u8], (u32, u32, u32, u32));

/// Kitty graphics quad placement & optional RGBA8 pixel upload payload.
pub struct KittyDrawQuad<'a> {
    pub image_id: u32,
    pub generation: u64,
    pub rect: [f32; 4],
    pub uv: [f32; 4],
    pub pixels: Option<(u32, u32, &'a [u8])>,
}

struct KittyGpuImage {
    image_id: u32,
    generation: u64,
    width: u32,
    height: u32,
    image: vk::Image,
    memory: vk::DeviceMemory,
    view: vk::ImageView,
    sampler: vk::Sampler,
    descriptor_set: vk::DescriptorSet,
}

const MAX_KITTY_IMAGES: u32 = 32;

/// Errors emitted by the Vulkan renderer.
#[derive(Debug, Error)]
pub enum VkError {
    #[error("failed to load Vulkan library: {0}")]
    Load(#[from] ash::LoadingError),
    #[error("Vulkan call failed: {0}")]
    Vk(#[from] vk::Result),
    #[error("VK_OHOS_surface extension or vkCreateSurfaceOHOS unavailable")]
    OhosSurfaceUnavailable,
    #[error("no suitable Vulkan 1.1 graphics/present queue found")]
    NoSuitableDevice,
    #[error("no matching Vulkan memory type found")]
    NoMemoryType,
    #[error("atlas upload region exceeds the staging buffer")]
    AtlasRegionTooLarge,
}

fn load_vulkan_entry() -> Result<ash::Entry, VkError> {
    if let Ok(entry) = unsafe { ash::Entry::load_from("libvulkan.so") } {
        return Ok(entry);
    }
    Ok(unsafe { ash::Entry::load()? })
}

/// Probes whether `libvulkan.so` and `VK_OHOS_surface` are loadable on this host.
pub fn probe_vulkan_1_1() -> Result<(u32, bool), VkError> {
    let entry = load_vulkan_entry()?;
    let api_version =
        unsafe { entry.try_enumerate_instance_version()? }.unwrap_or(vk::API_VERSION_1_0);
    let exts = unsafe { entry.enumerate_instance_extension_properties(None)? };
    let has_ohos_surface = exts.iter().any(|ext| {
        let name = unsafe { CStr::from_ptr(ext.extension_name.as_ptr()) };
        name == VK_OHOS_SURFACE_EXTENSION_NAME
    });
    Ok((api_version, has_ohos_surface))
}

struct AllocatedBuffer {
    buffer: vk::Buffer,
    memory: vk::DeviceMemory,
    mapped: *mut u8,
}

const RGBA8_ATLAS_SIZE: u32 = 1024;

struct AtlasTexture {
    size: u32,
    bpp: u32,
    image: vk::Image,
    memory: vk::DeviceMemory,
    view: vk::ImageView,
    sampler: vk::Sampler,
    staging: [AllocatedBuffer; FRAMES_IN_FLIGHT],
}

/// Surface/swapchain configuration resolved from the surface capabilities.
struct SwapchainSettings {
    format: vk::Format,
    color_space: vk::ColorSpaceKHR,
    min_image_count: u32,
    extent: vk::Extent2D,
    composite_alpha: vk::CompositeAlphaFlagsKHR,
    pre_transform: vk::SurfaceTransformFlagsKHR,
}

/// Minimal Vulkan 1.1 2-Pass Instanced renderer bound to an `OHNativeWindow*`.
pub struct VkRenderer {
    _entry: ash::Entry,
    instance: ash::Instance,
    surface_loader: khr::surface::Instance,
    surface: vk::SurfaceKHR,
    physical_device: vk::PhysicalDevice,
    device: ash::Device,
    queue: vk::Queue,
    swapchain_loader: khr::swapchain::Device,
    swapchain: vk::SwapchainKHR,
    format: vk::Format,
    extent: vk::Extent2D,
    render_pass: vk::RenderPass,
    image_views: Vec<vk::ImageView>,
    framebuffers: Vec<vk::Framebuffer>,
    command_pool: vk::CommandPool,
    command_buffers: [vk::CommandBuffer; FRAMES_IN_FLIGHT],
    descriptor_set_layout: vk::DescriptorSetLayout,
    descriptor_pool: vk::DescriptorPool,
    descriptor_set: vk::DescriptorSet,
    rgba_descriptor_set: vk::DescriptorSet,
    pipeline_layout: vk::PipelineLayout,
    bg_pipeline: vk::Pipeline,
    glyph_pipeline: vk::Pipeline,
    image_pipeline: vk::Pipeline,
    instance_buffer: AllocatedBuffer,
    atlas: AtlasTexture,
    atlas_initialized: bool,
    rgba_atlas: AtlasTexture,
    rgba_atlas_initialized: bool,
    image_descriptor_pool: Option<vk::DescriptorPool>,
    kitty_images: Vec<KittyGpuImage>,
    retired_kitty_images: [Vec<KittyGpuImage>; FRAMES_IN_FLIGHT],
    frame_staging: [Vec<AllocatedBuffer>; FRAMES_IN_FLIGHT],
    image_available: [vk::Semaphore; FRAMES_IN_FLIGHT],
    render_finished: [vk::Semaphore; FRAMES_IN_FLIGHT],
    in_flight: [vk::Fence; FRAMES_IN_FLIGHT],
    frame_index: usize,
    dirty: bool,
    bg_truncation_logged: bool,
}

// SAFETY: `VkRenderer` owns all Vulkan handles exclusively and is synchronized by `Mutex` in `term-bridge`.
unsafe impl Send for VkRenderer {}

/// Partially constructed renderer resources.
///
/// `VkRenderer::new` creates a long chain of Vulkan objects. Every early return
/// must release the objects created so far in reverse creation order instead of
/// leaking the instance, surface, device, swapchain or atlases. This guard owns
/// that partial state and is disarmed only once the finished renderer takes over.
struct InitGuard {
    instance: Option<ash::Instance>,
    surface_loader: Option<khr::surface::Instance>,
    surface: vk::SurfaceKHR,
    device: Option<ash::Device>,
    swapchain_loader: Option<khr::swapchain::Device>,
    swapchain: vk::SwapchainKHR,
    render_pass: vk::RenderPass,
    image_views: Vec<vk::ImageView>,
    framebuffers: Vec<vk::Framebuffer>,
    command_pool: vk::CommandPool,
    descriptor_set_layout: vk::DescriptorSetLayout,
    descriptor_pool: vk::DescriptorPool,
    pipeline_layout: vk::PipelineLayout,
    pipelines: [vk::Pipeline; 3],
    instance_buffer: Option<AllocatedBuffer>,
    atlas: Option<AtlasTexture>,
    rgba_atlas: Option<AtlasTexture>,
    image_available: [vk::Semaphore; FRAMES_IN_FLIGHT],
    render_finished: [vk::Semaphore; FRAMES_IN_FLIGHT],
    in_flight: [vk::Fence; FRAMES_IN_FLIGHT],
    armed: bool,
}

impl InitGuard {
    fn new() -> Self {
        Self {
            instance: None,
            surface_loader: None,
            surface: vk::SurfaceKHR::null(),
            device: None,
            swapchain_loader: None,
            swapchain: vk::SwapchainKHR::null(),
            render_pass: vk::RenderPass::null(),
            image_views: Vec::new(),
            framebuffers: Vec::new(),
            command_pool: vk::CommandPool::null(),
            descriptor_set_layout: vk::DescriptorSetLayout::null(),
            descriptor_pool: vk::DescriptorPool::null(),
            pipeline_layout: vk::PipelineLayout::null(),
            pipelines: [vk::Pipeline::null(); 3],
            instance_buffer: None,
            atlas: None,
            rgba_atlas: None,
            image_available: [vk::Semaphore::null(); FRAMES_IN_FLIGHT],
            render_finished: [vk::Semaphore::null(); FRAMES_IN_FLIGHT],
            in_flight: [vk::Fence::null(); FRAMES_IN_FLIGHT],
            armed: true,
        }
    }

    fn disarm(&mut self) {
        self.armed = false;
    }

    unsafe fn destroy_atlas(device: &ash::Device, atlas: AtlasTexture) {
        unsafe {
            for buffer in atlas.staging {
                device.unmap_memory(buffer.memory);
                device.destroy_buffer(buffer.buffer, None);
                device.free_memory(buffer.memory, None);
            }
            device.destroy_sampler(atlas.sampler, None);
            device.destroy_image_view(atlas.view, None);
            device.destroy_image(atlas.image, None);
            device.free_memory(atlas.memory, None);
        }
    }

    unsafe fn destroy_buffer(device: &ash::Device, buffer: AllocatedBuffer) {
        unsafe {
            device.unmap_memory(buffer.memory);
            device.destroy_buffer(buffer.buffer, None);
            device.free_memory(buffer.memory, None);
        }
    }
}

impl Drop for InitGuard {
    fn drop(&mut self) {
        if !self.armed {
            return;
        }
        unsafe {
            if let Some(device) = self.device.take() {
                let _ = device.device_wait_idle();
                for i in 0..FRAMES_IN_FLIGHT {
                    if self.in_flight[i] != vk::Fence::null() {
                        device.destroy_fence(self.in_flight[i], None);
                    }
                    if self.render_finished[i] != vk::Semaphore::null() {
                        device.destroy_semaphore(self.render_finished[i], None);
                    }
                    if self.image_available[i] != vk::Semaphore::null() {
                        device.destroy_semaphore(self.image_available[i], None);
                    }
                }
                for atlas in [self.rgba_atlas.take(), self.atlas.take()]
                    .into_iter()
                    .flatten()
                {
                    Self::destroy_atlas(&device, atlas);
                }
                if let Some(buffer) = self.instance_buffer.take() {
                    Self::destroy_buffer(&device, buffer);
                }
                for pipeline in self.pipelines {
                    if pipeline != vk::Pipeline::null() {
                        device.destroy_pipeline(pipeline, None);
                    }
                }
                if self.pipeline_layout != vk::PipelineLayout::null() {
                    device.destroy_pipeline_layout(self.pipeline_layout, None);
                }
                if self.descriptor_pool != vk::DescriptorPool::null() {
                    device.destroy_descriptor_pool(self.descriptor_pool, None);
                }
                if self.descriptor_set_layout != vk::DescriptorSetLayout::null() {
                    device.destroy_descriptor_set_layout(self.descriptor_set_layout, None);
                }
                if self.command_pool != vk::CommandPool::null() {
                    device.destroy_command_pool(self.command_pool, None);
                }
                for framebuffer in self.framebuffers.drain(..) {
                    device.destroy_framebuffer(framebuffer, None);
                }
                for view in self.image_views.drain(..) {
                    device.destroy_image_view(view, None);
                }
                if self.render_pass != vk::RenderPass::null() {
                    device.destroy_render_pass(self.render_pass, None);
                }
                if let Some(loader) = self.swapchain_loader.as_ref()
                    && self.swapchain != vk::SwapchainKHR::null()
                {
                    loader.destroy_swapchain(self.swapchain, None);
                }
                device.destroy_device(None);
            }
            if let Some(loader) = self.surface_loader.as_ref()
                && self.surface != vk::SurfaceKHR::null()
            {
                loader.destroy_surface(self.surface, None);
            }
            if let Some(instance) = self.instance.take() {
                instance.destroy_instance(None);
            }
        }
    }
}

/// Partially created Kitty GPU image.
///
/// Every early return from `create_kitty_gpu_image` must release the image,
/// memory, view, sampler and staging buffer created so far; the guard does that
/// in reverse order on drop and is disarmed once the image is registered.
struct KittyInit<'a> {
    device: &'a ash::Device,
    image: Option<vk::Image>,
    memory: Option<vk::DeviceMemory>,
    view: Option<vk::ImageView>,
    sampler: Option<vk::Sampler>,
    staging: Option<AllocatedBuffer>,
    armed: bool,
}

impl<'a> KittyInit<'a> {
    fn new(device: &'a ash::Device) -> Self {
        Self {
            device,
            image: None,
            memory: None,
            view: None,
            sampler: None,
            staging: None,
            armed: true,
        }
    }
}

impl Drop for KittyInit<'_> {
    fn drop(&mut self) {
        if !self.armed {
            return;
        }
        unsafe {
            if let Some(staging) = self.staging.take() {
                VkRenderer::destroy_buffer_with(self.device, staging);
            }
            if let Some(sampler) = self.sampler.take() {
                self.device.destroy_sampler(sampler, None);
            }
            if let Some(view) = self.view.take() {
                self.device.destroy_image_view(view, None);
            }
            if let Some(image) = self.image.take() {
                self.device.destroy_image(image, None);
            }
            if let Some(memory) = self.memory.take() {
                self.device.free_memory(memory, None);
            }
        }
    }
}

/// Partially created atlas texture: image, memory, view, sampler and the staging
/// buffer ring. Every early return from `create_atlas_texture` drops this guard,
/// which releases what was already created in reverse order.
struct AtlasInit<'a> {
    device: &'a ash::Device,
    image: Option<vk::Image>,
    memory: Option<vk::DeviceMemory>,
    view: Option<vk::ImageView>,
    sampler: Option<vk::Sampler>,
    staging: [Option<AllocatedBuffer>; FRAMES_IN_FLIGHT],
    armed: bool,
}

impl<'a> AtlasInit<'a> {
    fn new(device: &'a ash::Device) -> Self {
        Self {
            device,
            image: None,
            memory: None,
            view: None,
            sampler: None,
            staging: [None, None, None],
            armed: true,
        }
    }
}

impl Drop for AtlasInit<'_> {
    fn drop(&mut self) {
        if !self.armed {
            return;
        }
        unsafe {
            for slot in &mut self.staging {
                if let Some(buffer) = slot.take() {
                    VkRenderer::destroy_buffer_with(self.device, buffer);
                }
            }
            if let Some(sampler) = self.sampler.take() {
                self.device.destroy_sampler(sampler, None);
            }
            if let Some(view) = self.view.take() {
                self.device.destroy_image_view(view, None);
            }
            if let Some(image) = self.image.take() {
                self.device.destroy_image(image, None);
            }
            if let Some(memory) = self.memory.take() {
                self.device.free_memory(memory, None);
            }
        }
    }
}

impl VkRenderer {
    /// Creates a Vulkan 1.1 instance, `VK_OHOS_surface`, 2-Pass pipelines, and `R8` atlas.
    ///
    /// # Safety
    /// `window` must be a valid `OHNativeWindow*` owned by ArkUI `XComponent` for the lifetime of this renderer.
    pub unsafe fn new(
        window: *mut c_void,
        width: u32,
        height: u32,
        atlas_size: u32,
    ) -> Result<Self, VkError> {
        if window.is_null() {
            return Err(VkError::OhosSurfaceUnavailable);
        }

        let entry = load_vulkan_entry()?;
        let app_info = vk::ApplicationInfo::default()
            .application_name(c"StarShell")
            .engine_name(c"StarShellVK")
            .api_version(vk::API_VERSION_1_1);
        let ext_ptrs: [*const c_char; 2] = [
            khr::surface::NAME.as_ptr(),
            VK_OHOS_SURFACE_EXTENSION_NAME.as_ptr(),
        ];
        // Every early return below must release the Vulkan objects created so
        // far; `init` owns the partial state and tears it down in reverse order.
        let mut init = InitGuard::new();
        let instance = unsafe {
            entry.create_instance(
                &vk::InstanceCreateInfo::default()
                    .application_info(&app_info)
                    .enabled_extension_names(&ext_ptrs),
                None,
            )?
        };
        init.instance = Some(instance.clone());

        let create_surface_fn: PfnVkCreateSurfaceOhos = unsafe {
            let raw = entry
                .get_instance_proc_addr(instance.handle(), c"vkCreateSurfaceOHOS".as_ptr())
                .ok_or(VkError::OhosSurfaceUnavailable)?;
            core::mem::transmute(raw)
        };
        let surface_info = VkSurfaceCreateInfoOhos {
            s_type: vk::StructureType::from_raw(VK_STRUCTURE_TYPE_OHOS_SURFACE_CREATE_INFO),
            p_next: core::ptr::null(),
            flags: 0,
            window,
        };
        let mut surface = vk::SurfaceKHR::null();
        let res = unsafe {
            create_surface_fn(
                instance.handle(),
                &surface_info,
                core::ptr::null(),
                &mut surface,
            )
        };
        if res != vk::Result::SUCCESS {
            // `init` releases the instance; the surface was never created.
            return Err(VkError::Vk(res));
        }
        init.surface = surface;

        let surface_loader = khr::surface::Instance::new(&entry, &instance);
        init.surface_loader = Some(surface_loader.clone());
        let (physical_device, queue_family_index) =
            Self::pick_physical_device(&instance, &surface_loader, surface)?;

        let queue_priorities = [1.0_f32];
        let queue_info = [vk::DeviceQueueCreateInfo::default()
            .queue_family_index(queue_family_index)
            .queue_priorities(&queue_priorities)];
        let device_exts = [khr::swapchain::NAME.as_ptr()];
        let device = unsafe {
            instance.create_device(
                physical_device,
                &vk::DeviceCreateInfo::default()
                    .queue_create_infos(&queue_info)
                    .enabled_extension_names(&device_exts),
                None,
            )?
        };
        init.device = Some(device.clone());
        let queue = unsafe { device.get_device_queue(queue_family_index, 0) };
        let swapchain_loader = khr::swapchain::Device::new(&instance, &device);
        init.swapchain_loader = Some(swapchain_loader.clone());
        let extent = vk::Extent2D {
            width: width.max(1),
            height: height.max(1),
        };
        let swapchain_settings =
            Self::pick_swapchain_settings(&surface_loader, physical_device, surface, extent)?;
        let format = swapchain_settings.format;
        let swap_extent = swapchain_settings.extent;
        let swapchain = Self::create_swapchain(
            &swapchain_loader,
            surface,
            &swapchain_settings,
            vk::SwapchainKHR::null(),
        )?;
        init.swapchain = swapchain;
        let render_pass = Self::create_render_pass(&device, format)?;
        init.render_pass = render_pass;
        let (image_views, framebuffers) = Self::create_framebuffers(
            &device,
            &swapchain_loader,
            swapchain,
            render_pass,
            swap_extent,
            format,
        )?;
        init.image_views = image_views;
        init.framebuffers = framebuffers;

        let command_pool = unsafe {
            device.create_command_pool(
                &vk::CommandPoolCreateInfo::default()
                    .queue_family_index(queue_family_index)
                    .flags(vk::CommandPoolCreateFlags::RESET_COMMAND_BUFFER),
                None,
            )?
        };
        init.command_pool = command_pool;
        let cb_vec = unsafe {
            device.allocate_command_buffers(
                &vk::CommandBufferAllocateInfo::default()
                    .command_pool(command_pool)
                    .level(vk::CommandBufferLevel::PRIMARY)
                    .command_buffer_count(FRAMES_IN_FLIGHT as u32),
            )?
        };
        let command_buffers = [cb_vec[0], cb_vec[1], cb_vec[2]];

        let (descriptor_set_layout, descriptor_pool, descriptor_set, rgba_descriptor_set) =
            Self::create_descriptors(&device)?;
        init.descriptor_set_layout = descriptor_set_layout;
        init.descriptor_pool = descriptor_pool;
        let (pipeline_layout, bg_pipeline, glyph_pipeline, image_pipeline) =
            Self::create_pipelines(&device, render_pass, descriptor_set_layout)?;
        init.pipeline_layout = pipeline_layout;
        init.pipelines = [bg_pipeline, glyph_pipeline, image_pipeline];

        let instance_bytes = (FRAMES_IN_FLIGHT
            * MAX_INSTANCES_PER_FRAME
            * core::mem::size_of::<CellInstance>()) as u64;
        let instance_buffer = Self::create_buffer(
            &instance,
            &device,
            physical_device,
            instance_bytes,
            vk::BufferUsageFlags::VERTEX_BUFFER,
            vk::MemoryPropertyFlags::HOST_VISIBLE | vk::MemoryPropertyFlags::HOST_COHERENT,
        )?;
        init.instance_buffer = Some(instance_buffer);

        let atlas = Self::create_atlas_texture(
            &instance,
            &device,
            physical_device,
            atlas_size,
            vk::Format::R8_UNORM,
            1,
        )?;
        Self::update_atlas_descriptor(&device, descriptor_set, &atlas);
        init.atlas = Some(atlas);
        let rgba_atlas = Self::create_atlas_texture(
            &instance,
            &device,
            physical_device,
            RGBA8_ATLAS_SIZE,
            vk::Format::R8G8B8A8_UNORM,
            4,
        )?;
        Self::update_atlas_descriptor(&device, rgba_descriptor_set, &rgba_atlas);
        init.rgba_atlas = Some(rgba_atlas);

        for i in 0..FRAMES_IN_FLIGHT {
            init.image_available[i] =
                unsafe { device.create_semaphore(&vk::SemaphoreCreateInfo::default(), None)? };
            init.render_finished[i] =
                unsafe { device.create_semaphore(&vk::SemaphoreCreateInfo::default(), None)? };
            init.in_flight[i] = unsafe {
                device.create_fence(
                    &vk::FenceCreateInfo::default().flags(vk::FenceCreateFlags::SIGNALED),
                    None,
                )?
            };
        }

        // Everything is created: hand ownership to the renderer so the guard does
        // not tear it down again.
        let image_views = std::mem::take(&mut init.image_views);
        let framebuffers = std::mem::take(&mut init.framebuffers);
        let instance_buffer = init
            .instance_buffer
            .take()
            .expect("instance buffer created");
        let atlas = init.atlas.take().expect("atlas created");
        let rgba_atlas = init.rgba_atlas.take().expect("rgba atlas created");
        let image_available = init.image_available;
        let render_finished = init.render_finished;
        let in_flight = init.in_flight;
        let [bg_pipeline, glyph_pipeline, image_pipeline] = init.pipelines;
        init.disarm();

        Ok(Self {
            _entry: entry,
            instance,
            surface_loader,
            surface,
            physical_device,
            device,
            queue,
            swapchain_loader,
            swapchain,
            format,
            extent: swap_extent,
            render_pass,
            image_views,
            framebuffers,
            command_pool,
            command_buffers,
            descriptor_set_layout,
            descriptor_pool,
            descriptor_set,
            rgba_descriptor_set,
            pipeline_layout,
            bg_pipeline,
            glyph_pipeline,
            image_pipeline,
            instance_buffer,
            atlas,
            atlas_initialized: false,
            rgba_atlas,
            rgba_atlas_initialized: false,
            image_descriptor_pool: None,
            kitty_images: Vec::new(),
            retired_kitty_images: [Vec::new(), Vec::new(), Vec::new()],
            frame_staging: [Vec::new(), Vec::new(), Vec::new()],
            image_available,
            render_finished,
            in_flight,
            frame_index: 0,
            dirty: true,
            bg_truncation_logged: false,
        })
    }

    fn find_memory_type(
        instance: &ash::Instance,
        physical_device: vk::PhysicalDevice,
        type_filter: u32,
        props: vk::MemoryPropertyFlags,
    ) -> Result<u32, VkError> {
        let mem_props = unsafe { instance.get_physical_device_memory_properties(physical_device) };
        for i in 0..mem_props.memory_type_count {
            if (type_filter & (1 << i)) != 0
                && mem_props.memory_types[i as usize]
                    .property_flags
                    .contains(props)
            {
                return Ok(i);
            }
        }
        Err(VkError::NoMemoryType)
    }

    fn create_buffer(
        instance: &ash::Instance,
        device: &ash::Device,
        physical_device: vk::PhysicalDevice,
        size: u64,
        usage: vk::BufferUsageFlags,
        props: vk::MemoryPropertyFlags,
    ) -> Result<AllocatedBuffer, VkError> {
        let buffer = unsafe {
            device.create_buffer(
                &vk::BufferCreateInfo::default()
                    .size(size)
                    .usage(usage)
                    .sharing_mode(vk::SharingMode::EXCLUSIVE),
                None,
            )?
        };
        let req = unsafe { device.get_buffer_memory_requirements(buffer) };
        let mem_idx =
            match Self::find_memory_type(instance, physical_device, req.memory_type_bits, props) {
                Ok(idx) => idx,
                Err(err) => {
                    // Every early return releases the buffer created above.
                    unsafe { device.destroy_buffer(buffer, None) };
                    return Err(err);
                }
            };
        let memory = match unsafe {
            device.allocate_memory(
                &vk::MemoryAllocateInfo::default()
                    .allocation_size(req.size)
                    .memory_type_index(mem_idx),
                None,
            )
        } {
            Ok(memory) => memory,
            Err(err) => {
                unsafe { device.destroy_buffer(buffer, None) };
                return Err(VkError::Vk(err));
            }
        };
        if let Err(err) = unsafe { device.bind_buffer_memory(buffer, memory, 0) } {
            unsafe {
                device.destroy_buffer(buffer, None);
                device.free_memory(memory, None);
            }
            return Err(VkError::Vk(err));
        }
        let mapped =
            match unsafe { device.map_memory(memory, 0, size, vk::MemoryMapFlags::empty()) } {
                Ok(mapped) => mapped as *mut u8,
                Err(err) => {
                    unsafe {
                        device.destroy_buffer(buffer, None);
                        device.free_memory(memory, None);
                    }
                    return Err(VkError::Vk(err));
                }
            };
        Ok(AllocatedBuffer {
            buffer,
            memory,
            mapped,
        })
    }

    fn create_atlas_texture(
        instance: &ash::Instance,
        device: &ash::Device,
        physical_device: vk::PhysicalDevice,
        size: u32,
        format: vk::Format,
        bpp: u32,
    ) -> Result<AtlasTexture, VkError> {
        // Every early return releases the objects created so far through this guard.
        let mut init = AtlasInit::new(device);
        let image = unsafe {
            device.create_image(
                &vk::ImageCreateInfo::default()
                    .image_type(vk::ImageType::TYPE_2D)
                    .format(format)
                    .extent(vk::Extent3D {
                        width: size,
                        height: size,
                        depth: 1,
                    })
                    .mip_levels(1)
                    .array_layers(1)
                    .samples(vk::SampleCountFlags::TYPE_1)
                    .tiling(vk::ImageTiling::OPTIMAL)
                    .usage(vk::ImageUsageFlags::TRANSFER_DST | vk::ImageUsageFlags::SAMPLED)
                    .initial_layout(vk::ImageLayout::UNDEFINED),
                None,
            )?
        };
        init.image = Some(image);
        let req = unsafe { device.get_image_memory_requirements(image) };
        let mem_idx = Self::find_memory_type(
            instance,
            physical_device,
            req.memory_type_bits,
            vk::MemoryPropertyFlags::DEVICE_LOCAL,
        )?;
        let memory = unsafe {
            device.allocate_memory(
                &vk::MemoryAllocateInfo::default()
                    .allocation_size(req.size)
                    .memory_type_index(mem_idx),
                None,
            )?
        };
        init.memory = Some(memory);
        unsafe { device.bind_image_memory(image, memory, 0)? };

        let view = unsafe {
            device.create_image_view(
                &vk::ImageViewCreateInfo::default()
                    .image(image)
                    .view_type(vk::ImageViewType::TYPE_2D)
                    .format(format)
                    .subresource_range(vk::ImageSubresourceRange {
                        aspect_mask: vk::ImageAspectFlags::COLOR,
                        base_mip_level: 0,
                        level_count: 1,
                        base_array_layer: 0,
                        layer_count: 1,
                    }),
                None,
            )?
        };
        init.view = Some(view);
        let sampler = unsafe {
            device.create_sampler(
                &vk::SamplerCreateInfo::default()
                    .mag_filter(vk::Filter::LINEAR)
                    .min_filter(vk::Filter::LINEAR)
                    .address_mode_u(vk::SamplerAddressMode::CLAMP_TO_EDGE)
                    .address_mode_v(vk::SamplerAddressMode::CLAMP_TO_EDGE),
                None,
            )?
        };
        init.sampler = Some(sampler);

        let staging_bytes = (size * size * bpp) as u64;
        for slot in &mut init.staging {
            *slot = Some(Self::create_buffer(
                instance,
                device,
                physical_device,
                staging_bytes,
                vk::BufferUsageFlags::TRANSFER_SRC,
                vk::MemoryPropertyFlags::HOST_VISIBLE | vk::MemoryPropertyFlags::HOST_COHERENT,
            )?);
        }
        let staging = core::mem::take(&mut init.staging)
            .map(|slot| slot.expect("staging buffer created above"));
        init.armed = false;
        Ok(AtlasTexture {
            size,
            bpp,
            image,
            memory,
            view,
            sampler,
            staging,
        })
    }

    fn create_descriptors(
        device: &ash::Device,
    ) -> Result<
        (
            vk::DescriptorSetLayout,
            vk::DescriptorPool,
            vk::DescriptorSet,
            vk::DescriptorSet,
        ),
        VkError,
    > {
        let bindings = [vk::DescriptorSetLayoutBinding::default()
            .binding(0)
            .descriptor_type(vk::DescriptorType::COMBINED_IMAGE_SAMPLER)
            .descriptor_count(1)
            .stage_flags(vk::ShaderStageFlags::FRAGMENT)];
        let layout = unsafe {
            device.create_descriptor_set_layout(
                &vk::DescriptorSetLayoutCreateInfo::default().bindings(&bindings),
                None,
            )?
        };
        let pool_sizes = [vk::DescriptorPoolSize::default()
            .ty(vk::DescriptorType::COMBINED_IMAGE_SAMPLER)
            .descriptor_count(2)];
        let pool = match unsafe {
            device.create_descriptor_pool(
                &vk::DescriptorPoolCreateInfo::default()
                    .max_sets(2)
                    .pool_sizes(&pool_sizes),
                None,
            )
        } {
            Ok(pool) => pool,
            Err(err) => {
                unsafe { device.destroy_descriptor_set_layout(layout, None) };
                return Err(VkError::Vk(err));
            }
        };
        let layouts = [layout, layout];
        let sets = match unsafe {
            device.allocate_descriptor_sets(
                &vk::DescriptorSetAllocateInfo::default()
                    .descriptor_pool(pool)
                    .set_layouts(&layouts),
            )
        } {
            Ok(sets) => sets,
            Err(err) => {
                // Descriptor sets are freed with their pool.
                unsafe {
                    device.destroy_descriptor_pool(pool, None);
                    device.destroy_descriptor_set_layout(layout, None);
                }
                return Err(VkError::Vk(err));
            }
        };
        Ok((layout, pool, sets[0], sets[1]))
    }

    fn update_atlas_descriptor(device: &ash::Device, set: vk::DescriptorSet, atlas: &AtlasTexture) {
        let img_info = [vk::DescriptorImageInfo::default()
            .image_layout(vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL)
            .image_view(atlas.view)
            .sampler(atlas.sampler)];
        let write = [vk::WriteDescriptorSet::default()
            .dst_set(set)
            .dst_binding(0)
            .descriptor_type(vk::DescriptorType::COMBINED_IMAGE_SAMPLER)
            .image_info(&img_info)];
        unsafe { device.update_descriptor_sets(&write, &[]) };
    }

    fn create_shader_module(
        device: &ash::Device,
        bytes: &[u8],
    ) -> Result<vk::ShaderModule, VkError> {
        let words: Vec<u32> = bytes
            .as_chunks::<4>()
            .0
            .iter()
            .map(|&c| u32::from_le_bytes(c))
            .collect();
        Ok(unsafe {
            device
                .create_shader_module(&vk::ShaderModuleCreateInfo::default().code(&words), None)?
        })
    }

    fn create_pipelines(
        device: &ash::Device,
        render_pass: vk::RenderPass,
        set_layout: vk::DescriptorSetLayout,
    ) -> Result<(vk::PipelineLayout, vk::Pipeline, vk::Pipeline, vk::Pipeline), VkError> {
        let layouts = [set_layout];
        let pipeline_layout = unsafe {
            device.create_pipeline_layout(
                &vk::PipelineLayoutCreateInfo::default().set_layouts(&layouts),
                None,
            )?
        };
        // Shader modules are only needed while building the pipelines; every early
        // return releases the modules created so far plus the pipeline layout.
        let mut modules = Vec::with_capacity(4);
        for bytes in [
            include_bytes!("../shaders/quad.vert.spv").as_slice(),
            include_bytes!("../shaders/bg.frag.spv").as_slice(),
            include_bytes!("../shaders/glyph.frag.spv").as_slice(),
            include_bytes!("../shaders/image.frag.spv").as_slice(),
        ] {
            match Self::create_shader_module(device, bytes) {
                Ok(module) => modules.push(module),
                Err(err) => {
                    unsafe {
                        for module in modules {
                            device.destroy_shader_module(module, None);
                        }
                        device.destroy_pipeline_layout(pipeline_layout, None);
                    }
                    return Err(err);
                }
            }
        }
        let [vert_mod, bg_mod, glyph_mod, image_mod]: [vk::ShaderModule; 4] =
            modules.try_into().expect("four shader modules created");

        let binding_desc = [vk::VertexInputBindingDescription::default()
            .binding(0)
            .stride(core::mem::size_of::<CellInstance>() as u32)
            .input_rate(vk::VertexInputRate::INSTANCE)];
        let attr_desc = [
            vk::VertexInputAttributeDescription::default()
                .location(0)
                .binding(0)
                .format(vk::Format::R32G32B32A32_SFLOAT)
                .offset(0),
            vk::VertexInputAttributeDescription::default()
                .location(1)
                .binding(0)
                .format(vk::Format::R32G32B32A32_SFLOAT)
                .offset(16),
            vk::VertexInputAttributeDescription::default()
                .location(2)
                .binding(0)
                .format(vk::Format::R32_UINT)
                .offset(32),
            vk::VertexInputAttributeDescription::default()
                .location(3)
                .binding(0)
                .format(vk::Format::R32_UINT)
                .offset(36),
            vk::VertexInputAttributeDescription::default()
                .location(4)
                .binding(0)
                .format(vk::Format::R32_UINT)
                .offset(40),
        ];

        let vertex_input = vk::PipelineVertexInputStateCreateInfo::default()
            .vertex_binding_descriptions(&binding_desc)
            .vertex_attribute_descriptions(&attr_desc);
        let input_assembly = vk::PipelineInputAssemblyStateCreateInfo::default()
            .topology(vk::PrimitiveTopology::TRIANGLE_LIST);
        let viewport_state = vk::PipelineViewportStateCreateInfo::default()
            .viewport_count(1)
            .scissor_count(1);
        let rasterizer = vk::PipelineRasterizationStateCreateInfo::default()
            .polygon_mode(vk::PolygonMode::FILL)
            .cull_mode(vk::CullModeFlags::NONE)
            .line_width(1.0);
        let multisampling = vk::PipelineMultisampleStateCreateInfo::default()
            .rasterization_samples(vk::SampleCountFlags::TYPE_1);
        let dynamic_states = [vk::DynamicState::VIEWPORT, vk::DynamicState::SCISSOR];
        let dynamic_state =
            vk::PipelineDynamicStateCreateInfo::default().dynamic_states(&dynamic_states);

        let bg_blend_att = [vk::PipelineColorBlendAttachmentState::default()
            .color_write_mask(vk::ColorComponentFlags::RGBA)
            .blend_enable(false)];
        let glyph_blend_att = [vk::PipelineColorBlendAttachmentState::default()
            .color_write_mask(vk::ColorComponentFlags::RGBA)
            .blend_enable(true)
            .src_color_blend_factor(vk::BlendFactor::SRC_ALPHA)
            .dst_color_blend_factor(vk::BlendFactor::ONE_MINUS_SRC_ALPHA)
            .color_blend_op(vk::BlendOp::ADD)
            .src_alpha_blend_factor(vk::BlendFactor::ONE)
            .dst_alpha_blend_factor(vk::BlendFactor::ONE_MINUS_SRC_ALPHA)
            .alpha_blend_op(vk::BlendOp::ADD)];

        let bg_blend = vk::PipelineColorBlendStateCreateInfo::default().attachments(&bg_blend_att);
        let glyph_blend =
            vk::PipelineColorBlendStateCreateInfo::default().attachments(&glyph_blend_att);

        let bg_stages = [
            vk::PipelineShaderStageCreateInfo::default()
                .stage(vk::ShaderStageFlags::VERTEX)
                .module(vert_mod)
                .name(c"main"),
            vk::PipelineShaderStageCreateInfo::default()
                .stage(vk::ShaderStageFlags::FRAGMENT)
                .module(bg_mod)
                .name(c"main"),
        ];
        let glyph_stages = [
            vk::PipelineShaderStageCreateInfo::default()
                .stage(vk::ShaderStageFlags::VERTEX)
                .module(vert_mod)
                .name(c"main"),
            vk::PipelineShaderStageCreateInfo::default()
                .stage(vk::ShaderStageFlags::FRAGMENT)
                .module(glyph_mod)
                .name(c"main"),
        ];
        let image_stages = [
            vk::PipelineShaderStageCreateInfo::default()
                .stage(vk::ShaderStageFlags::VERTEX)
                .module(vert_mod)
                .name(c"main"),
            vk::PipelineShaderStageCreateInfo::default()
                .stage(vk::ShaderStageFlags::FRAGMENT)
                .module(image_mod)
                .name(c"main"),
        ];

        let infos = [
            vk::GraphicsPipelineCreateInfo::default()
                .stages(&bg_stages)
                .vertex_input_state(&vertex_input)
                .input_assembly_state(&input_assembly)
                .viewport_state(&viewport_state)
                .rasterization_state(&rasterizer)
                .multisample_state(&multisampling)
                .color_blend_state(&bg_blend)
                .dynamic_state(&dynamic_state)
                .layout(pipeline_layout)
                .render_pass(render_pass)
                .subpass(0),
            vk::GraphicsPipelineCreateInfo::default()
                .stages(&glyph_stages)
                .vertex_input_state(&vertex_input)
                .input_assembly_state(&input_assembly)
                .viewport_state(&viewport_state)
                .rasterization_state(&rasterizer)
                .multisample_state(&multisampling)
                .color_blend_state(&glyph_blend)
                .dynamic_state(&dynamic_state)
                .layout(pipeline_layout)
                .render_pass(render_pass)
                .subpass(0),
            vk::GraphicsPipelineCreateInfo::default()
                .stages(&image_stages)
                .vertex_input_state(&vertex_input)
                .input_assembly_state(&input_assembly)
                .viewport_state(&viewport_state)
                .rasterization_state(&rasterizer)
                .multisample_state(&multisampling)
                .color_blend_state(&glyph_blend)
                .dynamic_state(&dynamic_state)
                .layout(pipeline_layout)
                .render_pass(render_pass)
                .subpass(0),
        ];

        let modules = [vert_mod, bg_mod, glyph_mod, image_mod];
        let pipes = match unsafe {
            device.create_graphics_pipelines(vk::PipelineCache::null(), &infos, None)
        } {
            Ok(pipes) => pipes,
            Err((partial, err)) => {
                unsafe {
                    for pipeline in partial {
                        device.destroy_pipeline(pipeline, None);
                    }
                    for module in modules {
                        device.destroy_shader_module(module, None);
                    }
                    device.destroy_pipeline_layout(pipeline_layout, None);
                }
                return Err(VkError::Vk(err));
            }
        };

        unsafe {
            for module in modules {
                device.destroy_shader_module(module, None);
            }
        }
        Ok((pipeline_layout, pipes[0], pipes[1], pipes[2]))
    }

    fn pick_physical_device(
        instance: &ash::Instance,
        surface_loader: &khr::surface::Instance,
        surface: vk::SurfaceKHR,
    ) -> Result<(vk::PhysicalDevice, u32), VkError> {
        let devices = unsafe { instance.enumerate_physical_devices()? };
        for pdev in devices {
            let props = unsafe { instance.get_physical_device_queue_family_properties(pdev) };
            for (idx, q) in props.iter().enumerate() {
                let idx = idx as u32;
                let supports_gfx = q.queue_flags.contains(vk::QueueFlags::GRAPHICS);
                let supports_present = unsafe {
                    surface_loader.get_physical_device_surface_support(pdev, idx, surface)?
                };
                if supports_gfx && supports_present {
                    return Ok((pdev, idx));
                }
            }
        }
        Err(VkError::NoSuitableDevice)
    }

    /// Picks an sRGB surface format when the surface offers one, falling back to
    /// the first advertised format. An empty format list is a driver error, not
    /// a panic.
    fn pick_surface_format(
        formats: &[vk::SurfaceFormatKHR],
    ) -> Result<(vk::Format, vk::ColorSpaceKHR), VkError> {
        fn is_srgb(format: vk::Format) -> bool {
            matches!(
                format,
                vk::Format::B8G8R8A8_SRGB | vk::Format::R8G8B8A8_SRGB
            )
        }
        const PREFERRED: [(vk::Format, vk::ColorSpaceKHR); 2] = [
            (vk::Format::B8G8R8A8_SRGB, vk::ColorSpaceKHR::SRGB_NONLINEAR),
            (vk::Format::R8G8B8A8_SRGB, vk::ColorSpaceKHR::SRGB_NONLINEAR),
        ];
        for (format, color_space) in PREFERRED {
            if formats
                .iter()
                .any(|f| f.format == format && f.color_space == color_space)
            {
                return Ok((format, color_space));
            }
        }
        if let Some(chosen) = formats
            .iter()
            .find(|f| is_srgb(f.format) && f.color_space == vk::ColorSpaceKHR::SRGB_NONLINEAR)
            .or_else(|| formats.iter().find(|f| is_srgb(f.format)))
        {
            return Ok((chosen.format, chosen.color_space));
        }
        formats
            .first()
            .map(|f| (f.format, f.color_space))
            .ok_or(VkError::Vk(vk::Result::ERROR_FORMAT_NOT_SUPPORTED))
    }

    /// Picks the first composite-alpha mode the surface supports, preferring
    /// OPAQUE (the previous hard-coded value; not all surfaces support it).
    fn pick_composite_alpha(supported: vk::CompositeAlphaFlagsKHR) -> vk::CompositeAlphaFlagsKHR {
        const CANDIDATES: [vk::CompositeAlphaFlagsKHR; 4] = [
            vk::CompositeAlphaFlagsKHR::OPAQUE,
            vk::CompositeAlphaFlagsKHR::INHERIT,
            vk::CompositeAlphaFlagsKHR::PRE_MULTIPLIED,
            vk::CompositeAlphaFlagsKHR::POST_MULTIPLIED,
        ];
        CANDIDATES
            .into_iter()
            .find(|flags| supported.contains(*flags))
            .unwrap_or(vk::CompositeAlphaFlagsKHR::OPAQUE)
    }

    fn pick_swapchain_settings(
        surface_loader: &khr::surface::Instance,
        physical_device: vk::PhysicalDevice,
        surface: vk::SurfaceKHR,
        requested_extent: vk::Extent2D,
    ) -> Result<SwapchainSettings, VkError> {
        let caps = unsafe {
            surface_loader.get_physical_device_surface_capabilities(physical_device, surface)?
        };
        let formats = unsafe {
            surface_loader.get_physical_device_surface_formats(physical_device, surface)?
        };
        let (format, color_space) = Self::pick_surface_format(&formats)?;
        let max_image_count = if caps.max_image_count == 0 {
            u32::MAX
        } else {
            caps.max_image_count
        };
        let min_image_count = caps.min_image_count.saturating_add(1).min(max_image_count);
        let extent = if caps.current_extent.width != u32::MAX {
            caps.current_extent
        } else {
            requested_extent
        };
        Ok(SwapchainSettings {
            format,
            color_space,
            min_image_count,
            extent,
            composite_alpha: Self::pick_composite_alpha(caps.supported_composite_alpha),
            pre_transform: caps.current_transform,
        })
    }

    fn create_swapchain(
        swapchain_loader: &khr::swapchain::Device,
        surface: vk::SurfaceKHR,
        settings: &SwapchainSettings,
        old_swapchain: vk::SwapchainKHR,
    ) -> Result<vk::SwapchainKHR, VkError> {
        let swapchain = unsafe {
            swapchain_loader.create_swapchain(
                &vk::SwapchainCreateInfoKHR::default()
                    .surface(surface)
                    .min_image_count(settings.min_image_count)
                    .image_format(settings.format)
                    .image_color_space(settings.color_space)
                    .image_extent(settings.extent)
                    .image_array_layers(1)
                    .image_usage(vk::ImageUsageFlags::COLOR_ATTACHMENT)
                    .image_sharing_mode(vk::SharingMode::EXCLUSIVE)
                    .pre_transform(settings.pre_transform)
                    .composite_alpha(settings.composite_alpha)
                    .present_mode(vk::PresentModeKHR::FIFO)
                    .clipped(true)
                    .old_swapchain(old_swapchain),
                None,
            )?
        };
        Ok(swapchain)
    }

    fn create_render_pass(
        device: &ash::Device,
        format: vk::Format,
    ) -> Result<vk::RenderPass, VkError> {
        let color_attachment = [vk::AttachmentDescription::default()
            .format(format)
            .samples(vk::SampleCountFlags::TYPE_1)
            .load_op(vk::AttachmentLoadOp::CLEAR)
            .store_op(vk::AttachmentStoreOp::STORE)
            .stencil_load_op(vk::AttachmentLoadOp::DONT_CARE)
            .stencil_store_op(vk::AttachmentStoreOp::DONT_CARE)
            .initial_layout(vk::ImageLayout::UNDEFINED)
            .final_layout(vk::ImageLayout::PRESENT_SRC_KHR)];
        let color_ref = [vk::AttachmentReference::default()
            .attachment(0)
            .layout(vk::ImageLayout::COLOR_ATTACHMENT_OPTIMAL)];
        let subpass = [vk::SubpassDescription::default()
            .pipeline_bind_point(vk::PipelineBindPoint::GRAPHICS)
            .color_attachments(&color_ref)];
        Ok(unsafe {
            device.create_render_pass(
                &vk::RenderPassCreateInfo::default()
                    .attachments(&color_attachment)
                    .subpasses(&subpass),
                None,
            )?
        })
    }

    fn create_framebuffers(
        device: &ash::Device,
        swapchain_loader: &khr::swapchain::Device,
        swapchain: vk::SwapchainKHR,
        render_pass: vk::RenderPass,
        extent: vk::Extent2D,
        format: vk::Format,
    ) -> Result<(Vec<vk::ImageView>, Vec<vk::Framebuffer>), VkError> {
        let images = unsafe { swapchain_loader.get_swapchain_images(swapchain)? };
        let mut views = Vec::with_capacity(images.len());
        let mut fbs = Vec::with_capacity(images.len());
        for img in images {
            let view = match unsafe {
                device.create_image_view(
                    &vk::ImageViewCreateInfo::default()
                        .image(img)
                        .view_type(vk::ImageViewType::TYPE_2D)
                        .format(format)
                        .subresource_range(vk::ImageSubresourceRange {
                            aspect_mask: vk::ImageAspectFlags::COLOR,
                            base_mip_level: 0,
                            level_count: 1,
                            base_array_layer: 0,
                            layer_count: 1,
                        }),
                    None,
                )
            } {
                Ok(view) => view,
                Err(err) => {
                    // Release the partial swapchain attachments created so far.
                    unsafe {
                        for fb in fbs.drain(..) {
                            device.destroy_framebuffer(fb, None);
                        }
                        for view in views.drain(..) {
                            device.destroy_image_view(view, None);
                        }
                    }
                    return Err(VkError::Vk(err));
                }
            };
            let att = [view];
            let fb = match unsafe {
                device.create_framebuffer(
                    &vk::FramebufferCreateInfo::default()
                        .render_pass(render_pass)
                        .attachments(&att)
                        .width(extent.width)
                        .height(extent.height)
                        .layers(1),
                    None,
                )
            } {
                Ok(fb) => fb,
                Err(err) => {
                    unsafe {
                        device.destroy_image_view(view, None);
                        for fb in fbs.drain(..) {
                            device.destroy_framebuffer(fb, None);
                        }
                        for view in views.drain(..) {
                            device.destroy_image_view(view, None);
                        }
                    }
                    return Err(VkError::Vk(err));
                }
            };
            views.push(view);
            fbs.push(fb);
        }
        Ok((views, fbs))
    }

    pub fn extent(&self) -> (u32, u32) {
        // A null swapchain means the last resize failed after replacing it;
        // report no drawable extent so the caller retries the rebuild.
        if self.swapchain == vk::SwapchainKHR::null() {
            return (0, 0);
        }
        (self.extent.width, self.extent.height)
    }

    pub fn mark_dirty(&mut self) {
        self.dirty = true;
    }

    /// Human-readable GPU/driver identity for startup diagnostics (one-shot log).
    pub fn device_description(&self) -> String {
        let props = unsafe {
            self.instance
                .get_physical_device_properties(self.physical_device)
        };
        let name = unsafe { CStr::from_ptr(props.device_name.as_ptr()) };
        let api = props.api_version;
        format!(
            "gpu={} api={}.{}.{} driver=0x{:08x} vendor=0x{:04x} swapchain_fmt={:?}",
            name.to_string_lossy(),
            (api >> 22) & 0x7f,
            (api >> 12) & 0x3ff,
            api & 0xfff,
            props.driver_version,
            props.vendor_id,
            self.format
        )
    }

    /// Rebuilds the swapchain and everything bound to its format/size.
    ///
    /// New objects are fully created before any old object is destroyed, so a
    /// failure before the swapchain replacement leaves the previous renderer
    /// state untouched and usable. A swapchain cannot be rolled back once a
    /// replacement retires it, so a late failure (framebuffer allocation) drops
    /// the renderer into a recoverable state: the swapchain-dependent handles are
    /// dropped and the next resize rebuilds them from scratch.
    pub fn resize(&mut self, width: u32, height: u32) -> Result<(), VkError> {
        unsafe { self.device.device_wait_idle()? };
        let requested_extent = vk::Extent2D {
            width: width.max(1),
            height: height.max(1),
        };
        let settings = Self::pick_swapchain_settings(
            &self.surface_loader,
            self.physical_device,
            self.surface,
            requested_extent,
        )?;

        // (1) Format-bound objects do not depend on the swapchain; build them
        // first so a failure leaves the old swapchain and pipelines untouched.
        let rebuilt_format = if settings.format != self.format {
            let render_pass = Self::create_render_pass(&self.device, settings.format)?;
            match Self::create_pipelines(&self.device, render_pass, self.descriptor_set_layout) {
                Ok((layout, bg, glyph, image)) => Some((render_pass, layout, bg, glyph, image)),
                Err(err) => {
                    unsafe { self.device.destroy_render_pass(render_pass, None) };
                    return Err(err);
                }
            }
        } else {
            None
        };

        // (2) Replace the swapchain. The old swapchain stays valid (and the
        // renderer usable) when creation fails.
        let old_swapchain = self.swapchain;
        let new_swapchain = match Self::create_swapchain(
            &self.swapchain_loader,
            self.surface,
            &settings,
            old_swapchain,
        ) {
            Ok(swapchain) => swapchain,
            Err(err) => {
                if let Some((render_pass, layout, bg, glyph, image)) = rebuilt_format {
                    unsafe {
                        self.device.destroy_pipeline(bg, None);
                        self.device.destroy_pipeline(glyph, None);
                        self.device.destroy_pipeline(image, None);
                        self.device.destroy_pipeline_layout(layout, None);
                        self.device.destroy_render_pass(render_pass, None);
                    }
                }
                return Err(err);
            }
        };
        let new_format = settings.format;
        let new_extent = settings.extent;
        let new_render_pass = rebuilt_format
            .as_ref()
            .map_or(self.render_pass, |rebuilt| rebuilt.0);

        // (3) Framebuffers for the new swapchain. Creating the swapchain retired
        // the old one, so this is the only step that cannot fall back.
        let new_framebuffers = Self::create_framebuffers(
            &self.device,
            &self.swapchain_loader,
            new_swapchain,
            new_render_pass,
            new_extent,
            new_format,
        );
        let (new_views, new_framebuffers) = match new_framebuffers {
            Ok(pair) => pair,
            Err(err) => {
                unsafe {
                    self.swapchain_loader.destroy_swapchain(new_swapchain, None);
                    for fb in self.framebuffers.drain(..) {
                        self.device.destroy_framebuffer(fb, None);
                    }
                    for view in self.image_views.drain(..) {
                        self.device.destroy_image_view(view, None);
                    }
                    if old_swapchain != vk::SwapchainKHR::null() {
                        self.swapchain_loader.destroy_swapchain(old_swapchain, None);
                    }
                    if let Some((render_pass, layout, bg, glyph, image)) = rebuilt_format {
                        self.device.destroy_pipeline(bg, None);
                        self.device.destroy_pipeline(glyph, None);
                        self.device.destroy_pipeline(image, None);
                        self.device.destroy_pipeline_layout(layout, None);
                        self.device.destroy_render_pass(render_pass, None);
                    }
                }
                self.swapchain = vk::SwapchainKHR::null();
                self.dirty = true;
                return Err(err);
            }
        };

        // (4) Commit: swap in the new state, then release the old objects.
        unsafe {
            for fb in self.framebuffers.drain(..) {
                self.device.destroy_framebuffer(fb, None);
            }
            for view in self.image_views.drain(..) {
                self.device.destroy_image_view(view, None);
            }
            if let Some((render_pass, layout, bg, glyph, image)) = rebuilt_format {
                self.device.destroy_pipeline(self.bg_pipeline, None);
                self.device.destroy_pipeline(self.glyph_pipeline, None);
                self.device.destroy_pipeline(self.image_pipeline, None);
                self.device
                    .destroy_pipeline_layout(self.pipeline_layout, None);
                self.device.destroy_render_pass(self.render_pass, None);
                self.render_pass = render_pass;
                self.pipeline_layout = layout;
                self.bg_pipeline = bg;
                self.glyph_pipeline = glyph;
                self.image_pipeline = image;
            }
            if old_swapchain != vk::SwapchainKHR::null() {
                self.swapchain_loader.destroy_swapchain(old_swapchain, None);
            }
        }
        self.swapchain = new_swapchain;
        self.format = new_format;
        self.extent = new_extent;
        self.image_views = new_views;
        self.framebuffers = new_framebuffers;
        // The atlas image layouts are independent of the swapchain format and
        // stay SHADER_READ_ONLY_OPTIMAL across a resize; do not reset them.
        self.dirty = true;
        Ok(())
    }

    pub fn has_kitty_image(&self, image_id: u32, generation: u64) -> Option<(u32, u32)> {
        self.kitty_images
            .iter()
            .find(|img| img.image_id == image_id && img.generation == generation)
            .map(|img| (img.width, img.height))
    }

    unsafe fn destroy_buffer_with(device: &ash::Device, buf: AllocatedBuffer) {
        unsafe {
            device.unmap_memory(buf.memory);
            device.destroy_buffer(buf.buffer, None);
            device.free_memory(buf.memory, None);
        }
    }

    unsafe fn destroy_kitty_image(&self, img: KittyGpuImage) {
        unsafe {
            self.device.destroy_sampler(img.sampler, None);
            self.device.destroy_image_view(img.view, None);
            self.device.destroy_image(img.image, None);
            self.device.free_memory(img.memory, None);
        }
    }

    /// Waits for every submission in the frame ring, with a timeout.
    fn wait_all_in_flight(&self, timeout_ns: u64) -> Result<(), VkError> {
        unsafe {
            self.device
                .wait_for_fences(&self.in_flight, true, timeout_ns)?
        };
        Ok(())
    }

    /// Drops Kitty images created for the current frame whose pixel upload was
    /// never submitted, together with their staging buffers.
    ///
    /// # Safety
    /// Uploads must only contain images created by this frame.
    unsafe fn abort_kitty_uploads(&mut self, uploads: &mut Vec<(u32, u64, AllocatedBuffer)>) {
        unsafe {
            for (image_id, generation, staging) in uploads.drain(..) {
                if let Some(pos) = self
                    .kitty_images
                    .iter()
                    .position(|img| img.image_id == image_id && img.generation == generation)
                {
                    let img = self.kitty_images.remove(pos);
                    self.destroy_kitty_image(img);
                }
                Self::destroy_buffer_with(&self.device, staging);
            }
        }
    }

    /// Restores the fence of the ring slot to the signaled state after a failed
    /// vkQueueSubmit (the fence stayed unsignaled, so the ring would hang).
    unsafe fn recover_fence_after_failed_submit(&mut self, slot: usize) {
        unsafe {
            if let Ok(fence) = self.device.create_fence(
                &vk::FenceCreateInfo::default().flags(vk::FenceCreateFlags::SIGNALED),
                None,
            ) {
                self.device.destroy_fence(self.in_flight[slot], None);
                self.in_flight[slot] = fence;
            }
        }
    }

    fn retire_kitty_image(&mut self, img: KittyGpuImage) {
        let slot = self.frame_index % FRAMES_IN_FLIGHT;
        self.retired_kitty_images[slot].push(img);
    }

    unsafe fn flush_retired_kitty_images(&mut self, slot: usize) {
        let retired = core::mem::take(&mut self.retired_kitty_images[slot]);
        for old in retired {
            if let Some(pool) = self.image_descriptor_pool {
                unsafe {
                    let _ = self
                        .device
                        .free_descriptor_sets(pool, &[old.descriptor_set]);
                }
            }
            unsafe { self.destroy_kitty_image(old) };
        }
    }

    fn prune_inactive_kitty_images(&mut self, active_ids: &[u32]) {
        let mut i = 0;
        while i < self.kitty_images.len() {
            if !active_ids.contains(&self.kitty_images[i].image_id) {
                let old = self.kitty_images.remove(i);
                self.retire_kitty_image(old);
            } else {
                i += 1;
            }
        }
    }

    fn ensure_image_descriptor_pool(&mut self) -> Result<vk::DescriptorPool, VkError> {
        if let Some(pool) = self.image_descriptor_pool {
            return Ok(pool);
        }
        let pool_sizes = [vk::DescriptorPoolSize {
            ty: vk::DescriptorType::COMBINED_IMAGE_SAMPLER,
            descriptor_count: MAX_KITTY_IMAGES,
        }];
        let pool = unsafe {
            self.device.create_descriptor_pool(
                &vk::DescriptorPoolCreateInfo::default()
                    .flags(vk::DescriptorPoolCreateFlags::FREE_DESCRIPTOR_SET)
                    .max_sets(MAX_KITTY_IMAGES)
                    .pool_sizes(&pool_sizes),
                None,
            )?
        };
        self.image_descriptor_pool = Some(pool);
        Ok(pool)
    }

    fn create_kitty_gpu_image(
        &mut self,
        image_id: u32,
        generation: u64,
        width: u32,
        height: u32,
        rgba: &[u8],
    ) -> Result<(usize, AllocatedBuffer), VkError> {
        if let Some(pos) = self
            .kitty_images
            .iter()
            .position(|i| i.image_id == image_id)
        {
            let old = self.kitty_images.remove(pos);
            self.retire_kitty_image(old);
        } else if self.kitty_images.len() >= MAX_KITTY_IMAGES as usize {
            let old = self.kitty_images.remove(0);
            self.retire_kitty_image(old);
        }

        let pool = self.ensure_image_descriptor_pool()?;
        let mut init = KittyInit::new(&self.device);
        let image_info = vk::ImageCreateInfo::default()
            .image_type(vk::ImageType::TYPE_2D)
            .format(vk::Format::R8G8B8A8_UNORM)
            .extent(vk::Extent3D {
                width,
                height,
                depth: 1,
            })
            .mip_levels(1)
            .array_layers(1)
            .samples(vk::SampleCountFlags::TYPE_1)
            .tiling(vk::ImageTiling::OPTIMAL)
            .usage(vk::ImageUsageFlags::TRANSFER_DST | vk::ImageUsageFlags::SAMPLED)
            .sharing_mode(vk::SharingMode::EXCLUSIVE)
            .initial_layout(vk::ImageLayout::UNDEFINED);
        let image = unsafe { self.device.create_image(&image_info, None)? };
        init.image = Some(image);
        let req = unsafe { self.device.get_image_memory_requirements(image) };
        let mem_type = Self::find_memory_type(
            &self.instance,
            self.physical_device,
            req.memory_type_bits,
            vk::MemoryPropertyFlags::DEVICE_LOCAL,
        )?;
        let memory = unsafe {
            self.device.allocate_memory(
                &vk::MemoryAllocateInfo::default()
                    .allocation_size(req.size)
                    .memory_type_index(mem_type),
                None,
            )?
        };
        init.memory = Some(memory);
        unsafe { self.device.bind_image_memory(image, memory, 0)? };

        let view = unsafe {
            self.device.create_image_view(
                &vk::ImageViewCreateInfo::default()
                    .image(image)
                    .view_type(vk::ImageViewType::TYPE_2D)
                    .format(vk::Format::R8G8B8A8_UNORM)
                    .subresource_range(vk::ImageSubresourceRange {
                        aspect_mask: vk::ImageAspectFlags::COLOR,
                        base_mip_level: 0,
                        level_count: 1,
                        base_array_layer: 0,
                        layer_count: 1,
                    }),
                None,
            )?
        };
        init.view = Some(view);
        let sampler = unsafe {
            self.device.create_sampler(
                &vk::SamplerCreateInfo::default()
                    .mag_filter(vk::Filter::LINEAR)
                    .min_filter(vk::Filter::LINEAR)
                    .address_mode_u(vk::SamplerAddressMode::CLAMP_TO_EDGE)
                    .address_mode_v(vk::SamplerAddressMode::CLAMP_TO_EDGE)
                    .address_mode_w(vk::SamplerAddressMode::CLAMP_TO_EDGE),
                None,
            )?
        };
        init.sampler = Some(sampler);
        let byte_len = (width as usize)
            .saturating_mul(height as usize)
            .saturating_mul(4);
        let staging = Self::create_buffer(
            &self.instance,
            &self.device,
            self.physical_device,
            byte_len.max(4) as u64,
            vk::BufferUsageFlags::TRANSFER_SRC,
            vk::MemoryPropertyFlags::HOST_VISIBLE | vk::MemoryPropertyFlags::HOST_COHERENT,
        )?;
        init.staging = Some(staging);
        unsafe {
            let copy_len = rgba.len().min(byte_len);
            let mapped = init
                .staging
                .as_ref()
                .expect("staging buffer created above")
                .mapped;
            core::ptr::copy_nonoverlapping(rgba.as_ptr(), mapped, copy_len);
        }
        let layouts = [self.descriptor_set_layout];
        let sets = unsafe {
            self.device.allocate_descriptor_sets(
                &vk::DescriptorSetAllocateInfo::default()
                    .descriptor_pool(pool)
                    .set_layouts(&layouts),
            )?
        };
        let descriptor_set = sets[0];
        let img_info = [vk::DescriptorImageInfo::default()
            .image_layout(vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL)
            .image_view(view)
            .sampler(sampler)];
        let write = [vk::WriteDescriptorSet::default()
            .dst_set(descriptor_set)
            .dst_binding(0)
            .descriptor_type(vk::DescriptorType::COMBINED_IMAGE_SAMPLER)
            .image_info(&img_info)];
        unsafe { self.device.update_descriptor_sets(&write, &[]) };

        self.kitty_images.push(KittyGpuImage {
            image_id,
            generation,
            width,
            height,
            image,
            memory,
            view,
            sampler,
            descriptor_set,
        });
        let staging = init.staging.take().expect("staging buffer created above");
        init.armed = false;
        Ok((self.kitty_images.len() - 1, staging))
    }

    unsafe fn upload_atlas_region(
        device: &ash::Device,
        cb: vk::CommandBuffer,
        atlas: &AtlasTexture,
        frame_idx: usize,
        initialized: &mut bool,
        pixels: &[u8],
        dirty_rect: (u32, u32, u32, u32),
    ) -> Result<(), VkError> {
        let (rx, ry, rw, rh) = dirty_rect;
        let row_bytes = rw * atlas.bpp;
        let row_stride_bytes = (row_bytes + 3) & !3;
        let expected = (row_bytes * rh) as usize;
        let staging_bytes = (row_stride_bytes * rh) as usize;
        if pixels.len() < expected || staging_bytes > (atlas.size * atlas.size * atlas.bpp) as usize
        {
            return Err(VkError::AtlasRegionTooLarge);
        }
        let staging = &atlas.staging[frame_idx];
        let dst = staging.mapped;
        for row in 0..rh {
            let src_row = (row * row_bytes) as usize;
            let dst_row = (row * row_stride_bytes) as usize;
            unsafe {
                core::ptr::copy_nonoverlapping(
                    pixels.as_ptr().add(src_row),
                    dst.add(dst_row),
                    row_bytes as usize,
                );
            }
        }
        unsafe {
            // Flush the whole mapped allocation: drivers may require the range to
            // be aligned to the non-coherent atom size, and WHOLE_SIZE is always
            // valid for a mapping that covers the entire allocation.
            device.flush_mapped_memory_ranges(&[vk::MappedMemoryRange::default()
                .memory(staging.memory)
                .offset(0)
                .size(vk::WHOLE_SIZE)])?;
        }
        let old_layout = if *initialized {
            vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL
        } else {
            vk::ImageLayout::UNDEFINED
        };
        // A re-upload transitions from SHADER_READ_ONLY_OPTIMAL: the barrier must
        // wait for every fragment-shader read of the previous contents (src) before
        // the transfer write (dst) overwrites them.
        let (src_stage, src_access) = if *initialized {
            (
                vk::PipelineStageFlags::FRAGMENT_SHADER,
                vk::AccessFlags::SHADER_READ,
            )
        } else {
            (
                vk::PipelineStageFlags::TOP_OF_PIPE,
                vk::AccessFlags::empty(),
            )
        };
        let range = vk::ImageSubresourceRange {
            aspect_mask: vk::ImageAspectFlags::COLOR,
            base_mip_level: 0,
            level_count: 1,
            base_array_layer: 0,
            layer_count: 1,
        };
        let to_transfer = [vk::ImageMemoryBarrier::default()
            .old_layout(old_layout)
            .new_layout(vk::ImageLayout::TRANSFER_DST_OPTIMAL)
            .image(atlas.image)
            .subresource_range(range)
            .src_access_mask(src_access)
            .dst_access_mask(vk::AccessFlags::TRANSFER_WRITE)];
        unsafe {
            device.cmd_pipeline_barrier(
                cb,
                src_stage,
                vk::PipelineStageFlags::TRANSFER,
                vk::DependencyFlags::empty(),
                &[],
                &[],
                &to_transfer,
            );
        }
        let row_stride_texels = row_stride_bytes / atlas.bpp;
        let region = [vk::BufferImageCopy::default()
            .image_subresource(vk::ImageSubresourceLayers {
                aspect_mask: vk::ImageAspectFlags::COLOR,
                mip_level: 0,
                base_array_layer: 0,
                layer_count: 1,
            })
            .buffer_offset(0)
            .buffer_row_length(row_stride_texels)
            .buffer_image_height(0)
            .image_offset(vk::Offset3D {
                x: rx as i32,
                y: ry as i32,
                z: 0,
            })
            .image_extent(vk::Extent3D {
                width: rw,
                height: rh,
                depth: 1,
            })];
        unsafe {
            device.cmd_copy_buffer_to_image(
                cb,
                staging.buffer,
                atlas.image,
                vk::ImageLayout::TRANSFER_DST_OPTIMAL,
                &region,
            );
        }
        let to_shader = [vk::ImageMemoryBarrier::default()
            .old_layout(vk::ImageLayout::TRANSFER_DST_OPTIMAL)
            .new_layout(vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL)
            .image(atlas.image)
            .subresource_range(range)
            .src_access_mask(vk::AccessFlags::TRANSFER_WRITE)
            .dst_access_mask(vk::AccessFlags::SHADER_READ)];
        unsafe {
            device.cmd_pipeline_barrier(
                cb,
                vk::PipelineStageFlags::TRANSFER,
                vk::PipelineStageFlags::FRAGMENT_SHADER,
                vk::DependencyFlags::empty(),
                &[],
                &[],
                &to_shader,
            );
        }
        *initialized = true;
        Ok(())
    }

    pub fn render_if_dirty(
        &mut self,
        bg_instances: &[CellInstance],
        glyph_instances: &[CellInstance],
        atlas_r8: Option<AtlasUpdate<'_>>,
    ) -> Result<bool, VkError> {
        self.render_if_dirty_full(bg_instances, glyph_instances, &[], atlas_r8, None, &[])
    }

    pub fn render_if_dirty_with_images(
        &mut self,
        bg_instances: &[CellInstance],
        glyph_instances: &[CellInstance],
        atlas_r8: Option<AtlasUpdate<'_>>,
        images: &[KittyDrawQuad<'_>],
    ) -> Result<bool, VkError> {
        self.render_if_dirty_full(bg_instances, glyph_instances, &[], atlas_r8, None, images)
    }

    pub fn render_if_dirty_full(
        &mut self,
        bg_instances: &[CellInstance],
        glyph_instances: &[CellInstance],
        color_glyph_instances: &[CellInstance],
        atlas_r8: Option<AtlasUpdate<'_>>,
        atlas_rgba8: Option<AtlasUpdate<'_>>,
        images: &[KittyDrawQuad<'_>],
    ) -> Result<bool, VkError> {
        if !self.dirty || self.swapchain == vk::SwapchainKHR::null() || self.framebuffers.is_empty()
        {
            return Ok(false);
        }

        let idx = self.frame_index % FRAMES_IN_FLIGHT;
        let instance_stride = core::mem::size_of::<CellInstance>();
        let frame_offset_bytes = idx * MAX_INSTANCES_PER_FRAME * instance_stride;

        let active_ids: Vec<u32> = images.iter().map(|q| q.image_id).collect();
        self.prune_inactive_kitty_images(&active_ids);

        // ------------------------------------------------------------------
        // Cross-frame synchronization.
        //
        // * The instance buffer slice, command buffer and fence of this ring
        //   slot are reused every FRAMES_IN_FLIGHT frames, so that submission
        //   must have completed before this frame rewrites them.
        // * The atlas image is shared by all in-flight frames: its transfer
        //   write must wait for every previous submission, otherwise frame
        //   N-1/N-2 can still be sampling the texels being overwritten.
        // * Retired Kitty images and their descriptor sets may still be
        //   referenced by frames N-1/N-2; they are only freed once all fences
        //   have signalled. On timeout they are kept (leaked) rather than being
        //   destroyed while a GPU submission might still read them.
        // ------------------------------------------------------------------
        let atlas_pending = atlas_r8.is_some() || atlas_rgba8.is_some();
        unsafe {
            // Bounded wait: a wedged compositor must not block the render thread forever.
            // Returning before touching the ring buffers keeps this slot waitable next frame.
            if let Err(err) =
                self.device
                    .wait_for_fences(&[self.in_flight[idx]], true, GPU_SYNC_TIMEOUT_NS)
            {
                return Err(VkError::Vk(err));
            }
            if atlas_pending {
                self.wait_all_in_flight(GPU_SYNC_TIMEOUT_NS)?;
            }
            for stale in self.frame_staging[idx].drain(..) {
                Self::destroy_buffer_with(&self.device, stale);
            }
            if !self.retired_kitty_images[idx].is_empty()
                && self.wait_all_in_flight(GPU_SYNC_TIMEOUT_NS).is_ok()
            {
                self.flush_retired_kitty_images(idx);
            }
        }

        // ------------------------------------------------------------------
        // Kitty image uploads for this frame. Created before acquiring the
        // swapchain image so a failure here never leaves a signalled acquire
        // semaphore behind.
        // ------------------------------------------------------------------
        let mut uploaded_staging: Vec<(u32, u64, AllocatedBuffer)> = Vec::new();
        let mut draw_sets: Vec<(CellInstance, vk::DescriptorSet)> = Vec::new();
        if !images.is_empty() {
            draw_sets.reserve(images.len());
            for q in images {
                let upload_pixels = match q.pixels {
                    Some((w, h, rgba))
                        if w > 0
                            && h > 0
                            && self.has_kitty_image(q.image_id, q.generation).is_none() =>
                    {
                        Some((w, h, rgba))
                    }
                    _ => None,
                };
                if let Some((w, h, rgba)) = upload_pixels {
                    match self.create_kitty_gpu_image(q.image_id, q.generation, w, h, rgba) {
                        Ok((_, staging)) => {
                            uploaded_staging.push((q.image_id, q.generation, staging));
                        }
                        Err(err) => {
                            unsafe { self.abort_kitty_uploads(&mut uploaded_staging) };
                            return Err(err);
                        }
                    }
                }
                if let Some(gpu) = self
                    .kitty_images
                    .iter()
                    .find(|g| g.image_id == q.image_id && g.generation == q.generation)
                {
                    draw_sets.push((
                        CellInstance {
                            rect: q.rect,
                            uv: q.uv,
                            fg: 0xFFFFFFFF,
                            bg: 0,
                            flags: 0,
                            _pad: 0,
                        },
                        gpu.descriptor_set,
                    ));
                }
            }
        }

        // ------------------------------------------------------------------
        // Instance budgets. Very large grids can exceed the bg budget; log the
        // truncation once instead of silently dropping decorations.
        // ------------------------------------------------------------------
        let bg_count = bg_instances.len().min(MAX_INSTANCES_PER_FRAME / 2);
        if bg_instances.len() > bg_count && !self.bg_truncation_logged {
            self.bg_truncation_logged = true;
            eprintln!(
                "term-render-vk: bg instance budget {} exceeded ({} instances); \
                 decorations truncated",
                MAX_INSTANCES_PER_FRAME / 2,
                bg_instances.len()
            );
        }
        let remaining = MAX_INSTANCES_PER_FRAME - bg_count;
        let glyph_count = glyph_instances.len().min(remaining);
        let remaining_after_glyph = remaining - glyph_count;
        let color_glyph_count = color_glyph_instances.len().min(remaining_after_glyph);
        let img_count = draw_sets
            .len()
            .min(remaining_after_glyph - color_glyph_count);
        let glyph_offset_bytes = frame_offset_bytes + bg_count * instance_stride;
        let color_glyph_offset_bytes = glyph_offset_bytes + glyph_count * instance_stride;
        let img_offset_bytes = color_glyph_offset_bytes + color_glyph_count * instance_stride;

        let acquire_res = unsafe {
            self.swapchain_loader.acquire_next_image(
                self.swapchain,
                GPU_SYNC_TIMEOUT_NS,
                self.image_available[idx],
                vk::Fence::null(),
            )
        };
        let image_idx = match acquire_res {
            Ok((img_idx, _)) => img_idx,
            Err(vk::Result::ERROR_OUT_OF_DATE_KHR) => {
                unsafe { self.abort_kitty_uploads(&mut uploaded_staging) };
                self.resize(self.extent.width, self.extent.height)?;
                return Ok(false);
            }
            Err(e) => {
                unsafe { self.abort_kitty_uploads(&mut uploaded_staging) };
                return Err(VkError::Vk(e));
            }
        };
        let Some(framebuffer) = self.framebuffers.get(image_idx as usize).copied() else {
            // Defensive: framebuffers are rebuilt together with the swapchain,
            // so this is only reachable after a partial rebuild failure. Skip
            // the frame instead of indexing out of bounds; dirty stays set.
            unsafe { self.abort_kitty_uploads(&mut uploaded_staging) };
            return Ok(false);
        };

        unsafe {
            if bg_count > 0 {
                let dst = self.instance_buffer.mapped.add(frame_offset_bytes);
                let src_bytes = bytemuck::cast_slice(&bg_instances[..bg_count]);
                core::ptr::copy_nonoverlapping(src_bytes.as_ptr(), dst, src_bytes.len());
            }
            if glyph_count > 0 {
                let dst = self.instance_buffer.mapped.add(glyph_offset_bytes);
                let src_bytes = bytemuck::cast_slice(&glyph_instances[..glyph_count]);
                core::ptr::copy_nonoverlapping(src_bytes.as_ptr(), dst, src_bytes.len());
            }
            if color_glyph_count > 0 {
                let dst = self.instance_buffer.mapped.add(color_glyph_offset_bytes);
                let src_bytes = bytemuck::cast_slice(&color_glyph_instances[..color_glyph_count]);
                core::ptr::copy_nonoverlapping(src_bytes.as_ptr(), dst, src_bytes.len());
            }

            if img_count > 0 {
                let img_instances: Vec<CellInstance> = draw_sets[..img_count]
                    .iter()
                    .map(|(inst, _)| *inst)
                    .collect();
                let dst = self.instance_buffer.mapped.add(img_offset_bytes);
                let src_bytes = bytemuck::cast_slice(&img_instances);
                core::ptr::copy_nonoverlapping(src_bytes.as_ptr(), dst, src_bytes.len());
            }

            // The HarmonyOS emulator's Vulkan wrapper advertises HOST_COHERENT but
            // does not actually make host writes visible; flush explicitly (a no-op
            // on truly coherent memory).
            self.device
                .flush_mapped_memory_ranges(&[vk::MappedMemoryRange::default()
                    .memory(self.instance_buffer.memory)
                    .offset(0)
                    .size(vk::WHOLE_SIZE)])?;

            let cb = self.command_buffers[idx];
            self.device
                .reset_command_buffer(cb, vk::CommandBufferResetFlags::empty())?;
            self.device.begin_command_buffer(
                cb,
                &vk::CommandBufferBeginInfo::default()
                    .flags(vk::CommandBufferUsageFlags::ONE_TIME_SUBMIT),
            )?;

            if let Some((pixels, dirty_rect)) = atlas_r8 {
                Self::upload_atlas_region(
                    &self.device,
                    cb,
                    &self.atlas,
                    idx,
                    &mut self.atlas_initialized,
                    pixels,
                    dirty_rect,
                )?;
            }
            if let Some((pixels, dirty_rect)) = atlas_rgba8 {
                Self::upload_atlas_region(
                    &self.device,
                    cb,
                    &self.rgba_atlas,
                    idx,
                    &mut self.rgba_atlas_initialized,
                    pixels,
                    dirty_rect,
                )?;
            }

            for (image_id, generation, staging) in &uploaded_staging {
                let Some(gpu) = self
                    .kitty_images
                    .iter()
                    .find(|g| g.image_id == *image_id && g.generation == *generation)
                else {
                    continue;
                };
                let range = vk::ImageSubresourceRange {
                    aspect_mask: vk::ImageAspectFlags::COLOR,
                    base_mip_level: 0,
                    level_count: 1,
                    base_array_layer: 0,
                    layer_count: 1,
                };
                let to_transfer = [vk::ImageMemoryBarrier::default()
                    .old_layout(vk::ImageLayout::UNDEFINED)
                    .new_layout(vk::ImageLayout::TRANSFER_DST_OPTIMAL)
                    .image(gpu.image)
                    .subresource_range(range)
                    .dst_access_mask(vk::AccessFlags::TRANSFER_WRITE)];
                self.device.cmd_pipeline_barrier(
                    cb,
                    vk::PipelineStageFlags::TOP_OF_PIPE,
                    vk::PipelineStageFlags::TRANSFER,
                    vk::DependencyFlags::empty(),
                    &[],
                    &[],
                    &to_transfer,
                );
                let region = [vk::BufferImageCopy::default()
                    .image_subresource(vk::ImageSubresourceLayers {
                        aspect_mask: vk::ImageAspectFlags::COLOR,
                        mip_level: 0,
                        base_array_layer: 0,
                        layer_count: 1,
                    })
                    .image_extent(vk::Extent3D {
                        width: gpu.width,
                        height: gpu.height,
                        depth: 1,
                    })];
                self.device.cmd_copy_buffer_to_image(
                    cb,
                    staging.buffer,
                    gpu.image,
                    vk::ImageLayout::TRANSFER_DST_OPTIMAL,
                    &region,
                );
                let to_shader = [vk::ImageMemoryBarrier::default()
                    .old_layout(vk::ImageLayout::TRANSFER_DST_OPTIMAL)
                    .new_layout(vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL)
                    .image(gpu.image)
                    .subresource_range(range)
                    .src_access_mask(vk::AccessFlags::TRANSFER_WRITE)
                    .dst_access_mask(vk::AccessFlags::SHADER_READ)];
                self.device.cmd_pipeline_barrier(
                    cb,
                    vk::PipelineStageFlags::TRANSFER,
                    vk::PipelineStageFlags::FRAGMENT_SHADER,
                    vk::DependencyFlags::empty(),
                    &[],
                    &[],
                    &to_shader,
                );
            }

            let clear_values = [vk::ClearValue {
                color: vk::ClearColorValue {
                    float32: [0.0, 0.0, 0.0, 1.0],
                },
            }];
            self.device.cmd_begin_render_pass(
                cb,
                &vk::RenderPassBeginInfo::default()
                    .render_pass(self.render_pass)
                    .framebuffer(framebuffer)
                    .render_area(vk::Rect2D {
                        offset: vk::Offset2D { x: 0, y: 0 },
                        extent: self.extent,
                    })
                    .clear_values(&clear_values),
                vk::SubpassContents::INLINE,
            );

            let viewports = [vk::Viewport {
                x: 0.0,
                y: 0.0,
                width: self.extent.width as f32,
                height: self.extent.height as f32,
                min_depth: 0.0,
                max_depth: 1.0,
            }];
            let scissors = [vk::Rect2D {
                offset: vk::Offset2D { x: 0, y: 0 },
                extent: self.extent,
            }];
            self.device.cmd_set_viewport(cb, 0, &viewports);
            self.device.cmd_set_scissor(cb, 0, &scissors);

            if bg_count > 0 {
                let bufs = [self.instance_buffer.buffer];
                let offsets = [frame_offset_bytes as u64];
                self.device.cmd_bind_vertex_buffers(cb, 0, &bufs, &offsets);
                self.device.cmd_bind_pipeline(
                    cb,
                    vk::PipelineBindPoint::GRAPHICS,
                    self.bg_pipeline,
                );
                self.device.cmd_draw(cb, 6, bg_count as u32, 0, 0);
            }

            if glyph_count > 0 {
                let bufs = [self.instance_buffer.buffer];
                let offsets = [glyph_offset_bytes as u64];
                self.device.cmd_bind_vertex_buffers(cb, 0, &bufs, &offsets);
                self.device.cmd_bind_pipeline(
                    cb,
                    vk::PipelineBindPoint::GRAPHICS,
                    self.glyph_pipeline,
                );
                self.device.cmd_bind_descriptor_sets(
                    cb,
                    vk::PipelineBindPoint::GRAPHICS,
                    self.pipeline_layout,
                    0,
                    &[self.descriptor_set],
                    &[],
                );
                self.device.cmd_draw(cb, 6, glyph_count as u32, 0, 0);
            }

            if color_glyph_count > 0 {
                let bufs = [self.instance_buffer.buffer];
                let offsets = [color_glyph_offset_bytes as u64];
                self.device.cmd_bind_vertex_buffers(cb, 0, &bufs, &offsets);
                self.device.cmd_bind_pipeline(
                    cb,
                    vk::PipelineBindPoint::GRAPHICS,
                    self.image_pipeline,
                );
                self.device.cmd_bind_descriptor_sets(
                    cb,
                    vk::PipelineBindPoint::GRAPHICS,
                    self.pipeline_layout,
                    0,
                    &[self.rgba_descriptor_set],
                    &[],
                );
                self.device.cmd_draw(cb, 6, color_glyph_count as u32, 0, 0);
            }

            if img_count > 0 {
                let bufs = [self.instance_buffer.buffer];
                let offsets = [img_offset_bytes as u64];
                self.device.cmd_bind_vertex_buffers(cb, 0, &bufs, &offsets);
                self.device.cmd_bind_pipeline(
                    cb,
                    vk::PipelineBindPoint::GRAPHICS,
                    self.image_pipeline,
                );
                for (i, &(_, dset)) in draw_sets[..img_count].iter().enumerate() {
                    self.device.cmd_bind_descriptor_sets(
                        cb,
                        vk::PipelineBindPoint::GRAPHICS,
                        self.pipeline_layout,
                        0,
                        &[dset],
                        &[],
                    );
                    self.device.cmd_draw(cb, 6, 1, 0, i as u32);
                }
            }

            self.device.cmd_end_render_pass(cb);
            self.device.end_command_buffer(cb)?;

            let wait_sems = [self.image_available[idx]];
            let wait_stages = [vk::PipelineStageFlags::COLOR_ATTACHMENT_OUTPUT];
            let sig_sems = [self.render_finished[idx]];
            let cbs = [cb];
            // Reset the fence as late as possible: a failure while recording
            // the command buffer must leave the ring slot waitable.
            self.device.reset_fences(&[self.in_flight[idx]])?;
            if let Err(err) = self.device.queue_submit(
                self.queue,
                &[vk::SubmitInfo::default()
                    .wait_semaphores(&wait_sems)
                    .wait_dst_stage_mask(&wait_stages)
                    .command_buffers(&cbs)
                    .signal_semaphores(&sig_sems)],
                self.in_flight[idx],
            ) {
                // The fence was left unsignaled by the failed submit. The
                // recorded copy commands never ran, so the fresh Kitty images
                // and staging buffers can be discarded safely.
                self.recover_fence_after_failed_submit(idx);
                self.abort_kitty_uploads(&mut uploaded_staging);
                return Err(VkError::Vk(err));
            }

            let swapchains = [self.swapchain];
            let image_indices = [image_idx];
            let present_res = self.swapchain_loader.queue_present(
                self.queue,
                &vk::PresentInfoKHR::default()
                    .wait_semaphores(&sig_sems)
                    .swapchains(&swapchains)
                    .image_indices(&image_indices),
            );
            for (_, _, st) in uploaded_staging {
                self.frame_staging[idx].push(st);
            }
            match present_res {
                // Suboptimal means "presented, but the swapchain is no longer ideal":
                // keep using it and recreate lazily on OUT_OF_DATE. Recreating here
                // destroys the swapchain we just presented, which some compositors
                // (e.g. the HarmonyOS emulator) turn into a black surface.
                Ok(false) => {}
                Ok(true) | Err(vk::Result::SUBOPTIMAL_KHR) => {}
                Err(vk::Result::ERROR_OUT_OF_DATE_KHR) => {
                    // The image was not presented, so the frame still has to be
                    // rendered once the swapchain has been recreated.
                    return match self.resize(self.extent.width, self.extent.height) {
                        Ok(()) => Ok(false),
                        Err(err) => Err(err),
                    };
                }
                Err(e) => return Err(VkError::Vk(e)),
            }
        }

        self.frame_index = self.frame_index.wrapping_add(1);
        self.dirty = false;
        Ok(true)
    }
}

impl Drop for VkRenderer {
    fn drop(&mut self) {
        unsafe {
            let _ = self.device.device_wait_idle();
            for i in 0..FRAMES_IN_FLIGHT {
                self.device.destroy_semaphore(self.image_available[i], None);
                self.device.destroy_semaphore(self.render_finished[i], None);
                self.device.destroy_fence(self.in_flight[i], None);
            }
            for fb in self.framebuffers.drain(..) {
                self.device.destroy_framebuffer(fb, None);
            }
            for view in self.image_views.drain(..) {
                self.device.destroy_image_view(view, None);
            }
            self.device.destroy_pipeline(self.bg_pipeline, None);
            self.device.destroy_pipeline(self.glyph_pipeline, None);
            self.device.destroy_pipeline(self.image_pipeline, None);
            self.device
                .destroy_pipeline_layout(self.pipeline_layout, None);
            for slot in &mut self.frame_staging {
                for buf in slot.drain(..) {
                    Self::destroy_buffer_with(&self.device, buf);
                }
            }
            for img in core::mem::take(&mut self.kitty_images) {
                self.destroy_kitty_image(img);
            }
            for slot in 0..FRAMES_IN_FLIGHT {
                for img in core::mem::take(&mut self.retired_kitty_images[slot]) {
                    self.destroy_kitty_image(img);
                }
            }
            if let Some(pool) = self.image_descriptor_pool.take() {
                self.device.destroy_descriptor_pool(pool, None);
            }
            self.device
                .destroy_descriptor_pool(self.descriptor_pool, None);
            self.device
                .destroy_descriptor_set_layout(self.descriptor_set_layout, None);
            self.device.destroy_command_pool(self.command_pool, None);

            self.device.unmap_memory(self.instance_buffer.memory);
            self.device
                .destroy_buffer(self.instance_buffer.buffer, None);
            self.device.free_memory(self.instance_buffer.memory, None);

            for buf in &self.atlas.staging {
                self.device.unmap_memory(buf.memory);
                self.device.destroy_buffer(buf.buffer, None);
                self.device.free_memory(buf.memory, None);
            }
            self.device.destroy_sampler(self.atlas.sampler, None);
            self.device.destroy_image_view(self.atlas.view, None);
            self.device.destroy_image(self.atlas.image, None);
            self.device.free_memory(self.atlas.memory, None);

            for buf in &self.rgba_atlas.staging {
                self.device.unmap_memory(buf.memory);
                self.device.destroy_buffer(buf.buffer, None);
                self.device.free_memory(buf.memory, None);
            }
            self.device.destroy_sampler(self.rgba_atlas.sampler, None);
            self.device.destroy_image_view(self.rgba_atlas.view, None);
            self.device.destroy_image(self.rgba_atlas.image, None);
            self.device.free_memory(self.rgba_atlas.memory, None);

            self.device.destroy_render_pass(self.render_pass, None);
            if self.swapchain != vk::SwapchainKHR::null() {
                self.swapchain_loader
                    .destroy_swapchain(self.swapchain, None);
            }
            self.device.destroy_device(None);
            self.surface_loader.destroy_surface(self.surface, None);
            self.instance.destroy_instance(None);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn row_cache_hits_clean_rows_and_rebuilds_only_dirty_rows() {
        let mut cache = RowInstanceCache::new(3, 1);
        let inst = CellInstance::default();
        cache.set_row(0, 10, vec![inst], vec![inst], vec![]);
        cache.set_row(1, 10, vec![inst], vec![inst], vec![]);
        cache.set_row(2, 10, vec![inst], vec![], vec![]);
        assert!(cache.row_is_cached(0, 10));
        assert!(cache.row_is_cached(1, 10));
        assert!(cache.row_is_cached(2, 10));
        assert!(!cache.row_is_cached(0, 11));
        // Only the changed row is re-shaped; the other two revisions stay valid.
        cache.set_row(1, 11, vec![inst, inst], vec![inst], vec![]);
        assert!(cache.row_is_cached(0, 10));
        assert!(cache.row_is_cached(1, 11));
        assert!(cache.row_is_cached(2, 10));
        let mut bg = Vec::new();
        let mut glyph = Vec::new();
        let mut color = Vec::new();
        cache.append_to(&mut bg, &mut glyph, &mut color);
        assert_eq!(bg.len(), 4);
        assert_eq!(glyph.len(), 2);
        assert!(color.is_empty());
    }

    #[test]
    fn row_cache_invalidates_all_after_atlas_reset() {
        let mut cache = RowInstanceCache::new(2, 1);
        let inst = CellInstance::default();
        cache.set_row(0, 7, vec![inst], vec![inst], vec![]);
        cache.set_row(1, 7, vec![inst], vec![inst], vec![]);
        assert_eq!(cache.cached_row_count(), 2);
        cache.invalidate_all();
        assert_eq!(cache.cached_row_count(), 0);
        assert!(!cache.row_is_cached(0, 7));
        assert!(!cache.row_is_cached(1, 7));
    }

    #[test]
    fn row_cache_layout_epoch_change_invalidates_everything() {
        let mut cache = RowInstanceCache::new(2, 3);
        cache.set_row(0, 1, vec![CellInstance::default()], vec![], vec![]);
        assert!(!cache.ensure_layout(2, 3));
        assert!(cache.ensure_layout(4, 4));
        assert_eq!(cache.rows(), 4);
        assert_eq!(cache.cached_row_count(), 0);
    }
    #[test]
    fn cell_instance_layout_matches_shader_stride() {
        assert_eq!(core::mem::size_of::<CellInstance>(), 48);
    }

    fn surface_format(format: vk::Format, color_space: vk::ColorSpaceKHR) -> vk::SurfaceFormatKHR {
        vk::SurfaceFormatKHR {
            format,
            color_space,
        }
    }

    #[test]
    fn empty_surface_format_list_is_an_error_not_a_panic() {
        let err = VkRenderer::pick_surface_format(&[]).unwrap_err();
        assert!(matches!(
            err,
            VkError::Vk(vk::Result::ERROR_FORMAT_NOT_SUPPORTED)
        ));
    }

    #[test]
    fn srgb_surface_format_is_preferred() {
        let formats = [
            surface_format(
                vk::Format::B8G8R8A8_UNORM,
                vk::ColorSpaceKHR::SRGB_NONLINEAR,
            ),
            surface_format(vk::Format::R8G8B8A8_SRGB, vk::ColorSpaceKHR::SRGB_NONLINEAR),
        ];
        let (format, color_space) = VkRenderer::pick_surface_format(&formats).unwrap();
        assert_eq!(format, vk::Format::R8G8B8A8_SRGB);
        assert_eq!(color_space, vk::ColorSpaceKHR::SRGB_NONLINEAR);
    }

    #[test]
    fn non_srgb_surface_format_is_used_as_fallback() {
        let formats = [
            surface_format(
                vk::Format::B8G8R8A8_UNORM,
                vk::ColorSpaceKHR::SRGB_NONLINEAR,
            ),
            surface_format(
                vk::Format::R8G8B8A8_UNORM,
                vk::ColorSpaceKHR::SRGB_NONLINEAR,
            ),
        ];
        let (format, _) = VkRenderer::pick_surface_format(&formats).unwrap();
        assert_eq!(format, vk::Format::B8G8R8A8_UNORM);
    }

    #[test]
    fn composite_alpha_uses_a_supported_mode() {
        assert_eq!(
            VkRenderer::pick_composite_alpha(vk::CompositeAlphaFlagsKHR::INHERIT),
            vk::CompositeAlphaFlagsKHR::INHERIT
        );
        assert_eq!(
            VkRenderer::pick_composite_alpha(
                vk::CompositeAlphaFlagsKHR::OPAQUE | vk::CompositeAlphaFlagsKHR::INHERIT
            ),
            vk::CompositeAlphaFlagsKHR::OPAQUE
        );
    }
}
