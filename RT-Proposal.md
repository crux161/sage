# NIMBUS Engine: "Eshi" Ray Tracing Architecture

**Objective:** Implement "eshi", a scalable, decoupled hybrid ray tracing pipeline (homage to RAGE 9) within the NIMBUS engine. The system must gracefully scale from fully hardware-accelerated desktop GPUs down to software-only compute pipelines on low-power mobile SoCs.

---

## 1. Target Platforms & Capability Matrix

### A. Rockchip RK3588 (Mali-G610 MC4)
*   **Capability:** Software / Compute Only (No Hardware RTUs).
*   **API:** Vulkan Compute.
*   **Pipeline Strategy:**
    *   **Traversal:** Custom BVH traversal and ray-primitive intersections written entirely in Vulkan Compute shaders.
    *   **Acceleration Structure:** CPU-generated BVH passed via Shader Storage Buffer Objects (SSBOs).
    *   **Optimization:** Replace heavy triangle intersections with Signed Distance Fields (SDFs) for off-screen data. Rely heavily on Screen Space Reflections/Global Illumination (SSR/SSGI) first.
    *   **Denoising:** Offload AI denoising to the RK3588's 6 TOPS NPU using the RKNN toolkit to save GPU ALU cycles.

### B. MS-R1 (Modern ARM with Hardware RT)
*   **Capability:** Hardware Accelerated Ray Tracing.
*   **API:** Vulkan (`VK_KHR_ray_tracing_pipeline` or `VK_KHR_ray_query`).
*   **Pipeline Strategy:**
    *   **Traversal:** Utilize dedicated hardware RTUs.
    *   **Implementation:** Inline ray tracing (`ray_query`) is often more efficient on mobile/ARM architectures than full pipeline state objects, allowing you to cast rays directly from your existing compute or fragment shaders.
    *   **Fallback:** Can still utilize the hybrid screen-space first approach to maintain high framerates on mobile power budgets.

### C. Nvidia RTX 2080 Ti (Prototyping / Ground Truth)
*   **Capability:** High-End Hardware Accelerated Ray Tracing.
*   **API:** Vulkan RT or CUDA/OptiX.
*   **Pipeline Strategy:**
    *   **Role:** The baseline development and testing environment.
    *   **Implementation:** Build the uncompromised version of the "eshi" lighting model here to establish visual ground truth. 
    *   **CUDA Prototyping:** CUDA can be used for rapid prototyping of BVH traversal logic and denoising algorithms before porting them to Vulkan Compute for the RK3588.

### D. Apple Silicon (macOS / iOS)
*   **Capability:** Hardware Accelerated Ray Tracing (M3/A17 Pro and newer) / Compute-Accelerated (M1/M2).
*   **API:** Metal (Metal 3 / Metal Performance Shaders).
*   **Pipeline Strategy:**
    *   **Implementation:** Use the Metal Ray Tracing API (`MPSRayIntersector` for compute-based, or Metal 3's native RT pipelines).
    *   **Translation:** Requires an API abstraction layer in NIMBUS to translate Vulkan RT/Compute logic into Metal Shading Language (MSL).

---

## 2. Decoupling Strategy for NIMBUS

To support both hardware (2080 Ti, Metal, MS-R1) and software (RK3588) paths without rewriting the core lighting logic, NIMBUS needs a heavily abstracted backend:

### Phase 1: The Hybrid Foundation
Regardless of the hardware, the base rendering pass should remain the same:
1.  **G-Buffer Generation:** Output standard PBR attributes (Albedo, Normals, Depth, Roughness).
2.  **Screen-Space Marching:** Perform SSR and SSGI. Mark pixels that fail the screen-space march (e.g., off-screen reflections, occluded bounce lighting) in a stencil buffer or ray generation mask.

### Phase 2: The Abstraction Layer (The "Ray Caster")
Create a generic `RayTracer` interface in NIMBUS. This interface dispatches the work based on hardware capabilities:

*   **Path A: `VK_KHR_ray_query` (MS-R1, RTX 2080 Ti)**
    *   Takes the ray generation mask.
    *   Casts hardware rays against the Vulkan Top-Level Acceleration Structure (TLAS).
*   **Path B: Metal Ray Tracing (Apple)**
    *   Takes the ray generation mask.
    *   Uses Metal API equivalent for intersection.
*   **Path C: Vulkan Compute Fallback (RK3588)**
    *   Takes the ray generation mask.
    *   Dispatches compute shaders to step through the custom SDF/Voxel grid or SSBO BVH.

### Phase 3: Unified Reconstruction (Denoising)
The output from any of the above paths will be sparse, noisy data (e.g., 1 ray per 4 pixels). 
*   Pass the noisy RT buffer, motion vectors, and G-buffer depth/normals into a unified spatial-temporal denoiser. 
*   **RK3588 Specific:** Route this data stream out of the GPU memory space and into the NPU for specialized, low-power reconstruction.