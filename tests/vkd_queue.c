/* vkd_queue.exe - direct driver calls (ours): the window code submits on the program's queue (vkAcquireNextImageKHR signalling a semaphore),
   which the program need not guard with its queue lock. One thread submits all the time under that lock while another acquires, renders and
   presents; ntlayer-direct (NT_VKD_QCHECK=1) reports if two driver calls on the queue ever overlap.
   usage: vkd_queue.exe <result-file>     Build: gpu/build-nekovk.sh */
#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_WIN32_KHR
#include <windows.h>
#include <vulkan/vulkan.h>
#include <stdio.h>
#define FRAMES 600
#define FNS(X) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkCreateDevice) X(vkGetDeviceQueue) \
    X(vkCreateWin32SurfaceKHR) X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) X(vkCreateSwapchainKHR) X(vkAcquireNextImageKHR) X(vkQueuePresentKHR) \
    X(vkQueueSubmit) X(vkQueueWaitIdle) X(vkCreateSemaphore) X(vkDeviceWaitIdle) X(vkGetSwapchainImagesKHR) X(vkDestroySwapchainKHR)
#define DECL(n) static PFN_##n n;
FNS(DECL)
static FILE *out;
#define CK(x) do { VkResult r_ = (x); if (r_ < 0) { fprintf(out, "SUMMARY FAIL %s = %d\n", #x, r_); fclose(out); ExitProcess(2); } } while (0)
static VkQueue queue; static CRITICAL_SECTION qlock; static volatile LONG stop; static volatile LONG submits;
static DWORD WINAPI submitter(void *a)
{
    (void)a;
    while (!stop) {
        VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
        EnterCriticalSection(&qlock); CK(vkQueueSubmit(queue, 1, &si, 0)); if (!(submits & 255)) CK(vkQueueWaitIdle(queue)); LeaveCriticalSection(&qlock);
        InterlockedIncrement(&submits);
    }
    return 0;
}
static LRESULT CALLBACK wp(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcA(h, m, w, l); }
int main(int argc, char **argv)
{
    out = fopen(argc > 1 ? argv[1] : "C:\\res.txt", "w"); if (!out) return 2;
    InitializeCriticalSection(&qlock);
    WNDCLASSA wc = { 0 }; wc.lpfnWndProc = wp; wc.hInstance = GetModuleHandleA(0); wc.lpszClassName = "vkdq"; RegisterClassA(&wc);
    HWND hw = CreateWindowA("vkdq", "vkd_queue", WS_OVERLAPPEDWINDOW, 40, 40, 320, 240, 0, 0, wc.hInstance, 0); ShowWindow(hw, SW_SHOW);
    HMODULE vk = LoadLibraryA("vulkan-1.dll"); PFN_vkGetInstanceProcAddr gipa = (void *)GetProcAddress(vk, "vkGetInstanceProcAddr");
    PFN_vkCreateInstance create = (void *)gipa(0, "vkCreateInstance");
    const char *iext[] = { "VK_KHR_surface", "VK_KHR_win32_surface" };
    VkApplicationInfo ai = { VK_STRUCTURE_TYPE_APPLICATION_INFO, 0, "vkd_queue", 1, "nekont", 1, VK_API_VERSION_1_1 };
    VkInstanceCreateInfo ic = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, 0, 0, &ai, 0, 0, 2, iext }; VkInstance inst; CK(create(&ic, 0, &inst));
#define LOAD(n) n = (PFN_##n)gipa(inst, #n);
    FNS(LOAD)
    VkWin32SurfaceCreateInfoKHR sci = { VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR, 0, 0, wc.hInstance, hw }; VkSurfaceKHR surf; CK(vkCreateWin32SurfaceKHR(inst, &sci, 0, &surf));
    uint32_t n = 8; VkPhysicalDevice pds[8], pd = 0; vkEnumeratePhysicalDevices(inst, &n, pds);
    for (uint32_t i = 0; i < n; i++) { VkPhysicalDeviceProperties p; vkGetPhysicalDeviceProperties(pds[i], &p); if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU && !pd) pd = pds[i]; }
    if (!pd) pd = pds[0];
    uint32_t qn = 16, q; VkQueueFamilyProperties qf[16]; vkGetPhysicalDeviceQueueFamilyProperties(pd, &qn, qf);
    for (q = 0; q < qn && !(qf[q].queueFlags & VK_QUEUE_GRAPHICS_BIT); q++) ;
    const char *dext[] = { "VK_KHR_swapchain" }; float prio = 1;
    VkDeviceQueueCreateInfo qc = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, 0, 0, q, 1, &prio };
    VkDeviceCreateInfo dc = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, 0, 0, 1, &qc, 0, 0, 1, dext }; VkDevice dev; CK(vkCreateDevice(pd, &dc, 0, &dev));
    vkGetDeviceQueue(dev, q, 0, &queue);
    VkSurfaceCapabilitiesKHR caps; CK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pd, surf, &caps));
    VkSwapchainCreateInfoKHR sc = { VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, 0, 0, surf, 3, VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR, caps.currentExtent, 1,
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, 0, caps.currentTransform, VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR, 1, 0 };
    VkSwapchainKHR swc; CK(vkCreateSwapchainKHR(dev, &sc, 0, &swc));
    VkSemaphoreCreateInfo sm = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO }; VkSemaphore acq; CK(vkCreateSemaphore(dev, &sm, 0, &acq));
    HANDLE t = CreateThread(0, 0, submitter, 0, 0, 0);
    int frames = 0;
    for (; frames < FRAMES; frames++) {
        MSG msg; while (PeekMessageA(&msg, 0, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageA(&msg); }
        uint32_t idx; CK(vkAcquireNextImageKHR(dev, swc, UINT64_MAX, acq, 0, &idx));   /* no queue lock: the program need not hold one here */
        VkPipelineStageFlags st = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, 0, 1, &acq, &st };
        VkPresentInfoKHR pi = { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, 0, 0, 0, 1, &swc, &idx };
        EnterCriticalSection(&qlock); CK(vkQueueSubmit(queue, 1, &si, 0)); CK(vkQueuePresentKHR(queue, &pi)); CK(vkQueueWaitIdle(queue)); LeaveCriticalSection(&qlock);
    }
    stop = 1; WaitForSingleObject(t, 10000);
    CK(vkDeviceWaitIdle(dev)); vkDestroySwapchainKHR(dev, swc, 0);
    fprintf(out, "SUMMARY frames=%d fail=%d\n", frames, submits < 100); fclose(out);
    return 0;
}
