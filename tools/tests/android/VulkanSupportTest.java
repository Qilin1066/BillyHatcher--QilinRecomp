package io.github.qilin1066.billy;

// What the launcher says of the phone's Vulkan version (VulkanSupport) on a desktop JVM.
public final class VulkanSupportTest {
    static int checks;
    static void check(boolean value, String message) {
        ++checks;
        if (!value) throw new AssertionError(message);
    }
    public static void main(String[] args) {
        check(VulkanSupport.enough(0x00403000) && VulkanSupport.enough(0x00404000), "Vulkan 1.3 and 1.4 are enough");
        check(!VulkanSupport.enough(0x00402000) && !VulkanSupport.enough(0x00401000) && !VulkanSupport.enough(0), "below 1.3 is not");
        check(VulkanSupport.name(0x00401080).equals("Vulkan 1.1") && VulkanSupport.name(0).equals("no Vulkan"), "the version's name");
        check(VulkanSupport.status(0x00401000).equals("This device has Vulkan 1.1. The game needs Vulkan 1.3."), "the status line");
        System.out.println("Vulkan version: " + checks + " checks passed");
    }
}
