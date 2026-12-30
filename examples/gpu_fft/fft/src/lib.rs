//! Batched forward complex FFTs on the GPU for C++: cubek-fft on wgpu. Knows nothing about pipelines.

use std::collections::VecDeque;
use std::future::Future;
use std::pin::Pin;

use cubecl::bytes::Bytes;
use cubecl::client::Client;
use cubecl::prelude::*;
use cubecl::server::ServerError;
use cubecl::std::tensor::TensorHandle;
use cubecl::wgpu::{init_device, try_init_setup, AutoGraphicsApi, RuntimeOptions, WgpuDevice};
use cubek_fft::{cfft, FftMode};

type Result<T> = std::result::Result<T, Box<dyn std::error::Error>>;

#[cxx::bridge(namespace = "gpu")]
mod ffi {
    extern "Rust" {
        /// Submissions are independent, so several can be in flight. Results come out in order.
        type Fft;

        /// For submissions of `batch` transforms of `size` points each. Throws if there is no usable GPU.
        fn make_fft(size: usize, batch: usize) -> Result<Box<Fft>>;

        /// The GPU in use, and the API that wgpu uses it through.
        fn adapter(self: &Fft) -> &str;

        /// Starts a batch of transforms. Returns without waiting for the result.
        fn submit(self: &mut Fft, re: &[f32], im: &[f32]);

        /// Waits for the oldest submission and copies its result.
        fn collect(self: &mut Fft, re: &mut [f32], im: &mut [f32]) -> Result<()>;
    }
}

type Readback = Pin<Box<dyn Future<Output = std::result::Result<Vec<Bytes>, ServerError>> + Send>>;

struct Fft {
    shape: Vec<usize>,
    adapter: String,
    gpu: &'static Client,
    /// Oldest first.
    pending: VecDeque<Readback>,
}

/// C++ may move it to another thread. This does not compile if that is not allowed.
const _: fn() = || {
    fn assert_send<T: Send>() {}
    assert_send::<Fft>();
};

fn make_fft(size: usize, batch: usize) -> Result<Box<Fft>> {
    let device = WgpuDevice::default();
    let setup = try_init_setup::<AutoGraphicsApi>(&device, RuntimeOptions::default())?;
    let info = setup.adapter.get_info();
    let gpu = cubecl::Device::Wgpu(init_device(setup, RuntimeOptions::default())).client();
    Ok(Box::new(Fft {
        shape: vec![batch, size],
        adapter: format!("{} ({:?})", info.name, info.backend),
        // Readbacks borrow the client while they are pending, so it lives as long as the program.
        gpu: Box::leak(Box::new(gpu)),
        pending: VecDeque::new(),
    }))
}

impl Fft {
    fn adapter(&self) -> &str {
        &self.adapter
    }

    fn submit(&mut self, re: &[f32], im: &[f32]) {
        let float = f32::elem_type_native();
        let upload = |part: &[f32]| {
            let handle = self.gpu.create_from_slice(bytemuck::cast_slice(part));
            TensorHandle::new_contiguous(self.shape.clone(), handle, float)
        };
        let (re, im) = cfft(self.gpu, upload(re), upload(im), 1, float, FftMode::Forward);
        // Submits everything recorded so far. The result is only waited for in `collect`.
        let readback = self.gpu.read_async(vec![re.handle, im.handle]);
        self.pending.push_back(Box::pin(readback));
    }

    fn collect(&mut self, re: &mut [f32], im: &mut [f32]) -> Result<()> {
        let readback = self.pending.pop_front().ok_or("nothing was submitted")?;
        let parts = pollster::block_on(readback)?;
        let [new_re, new_im] = &parts[..] else {
            return Err("the GPU returned an unexpected number of buffers".into());
        };
        re.copy_from_slice(bytemuck::cast_slice(new_re));
        im.copy_from_slice(bytemuck::cast_slice(new_im));
        Ok(())
    }
}
