// Optional Linux integration test. Compile the actual helper Skin entry with
// tests/test_gpu_skin.sh, run it on Vulkan and compare poses with SkinPoint.
#include "rt_skin.hpp"
#include <vulkan/vulkan.hpp>
#include <fstream>
#include <iostream>
#include <stdexcept>

static void check(vk::PhysicalDevice gpu, unsigned family, const std::vector<uint32_t>& code)
{
    float priority = 1;
    vk::DeviceQueueCreateInfo queues({},family,1,&priority);
    auto device = gpu.createDeviceUnique(vk::DeviceCreateInfo({},queues));
    vk::DescriptorSetLayoutBinding bindings[4];
    for (unsigned i=0; i<4; ++i)
        bindings[i] = vk::DescriptorSetLayoutBinding(i,i==3 ? vk::DescriptorType::eUniformBuffer :
            vk::DescriptorType::eStorageBuffer,1,vk::ShaderStageFlagBits::eCompute);
    auto layout = device->createDescriptorSetLayoutUnique(vk::DescriptorSetLayoutCreateInfo({},bindings));
    auto pipelineLayout = device->createPipelineLayoutUnique(vk::PipelineLayoutCreateInfo({},*layout));
    auto shader = device->createShaderModuleUnique(vk::ShaderModuleCreateInfo({},code.size()*4,code.data()));
    vk::PipelineShaderStageCreateInfo stage({},vk::ShaderStageFlagBits::eCompute,*shader,"Skin");
    auto pipeline = device->createComputePipelineUnique({},vk::ComputePipelineCreateInfo({},stage,*pipelineLayout)).value;
    vk::DescriptorPoolSize sizes[] = {{vk::DescriptorType::eStorageBuffer,3},{vk::DescriptorType::eUniformBuffer,1}};
    auto pool = device->createDescriptorPoolUnique(vk::DescriptorPoolCreateInfo({},1,sizes));
    auto set = device->allocateDescriptorSets(vk::DescriptorSetAllocateInfo(*pool,*layout))[0];
    constexpr uint32_t page=4096, count=67;
    vk::UniqueDeviceMemory memory;
    auto buffer = device->createBufferUnique(vk::BufferCreateInfo({},4*page,
        vk::BufferUsageFlagBits::eStorageBuffer|vk::BufferUsageFlagBits::eUniformBuffer));
    auto req = device->getBufferMemoryRequirements(*buffer);
    auto props = gpu.getMemoryProperties();
    auto host = vk::MemoryPropertyFlagBits::eHostVisible|vk::MemoryPropertyFlagBits::eHostCoherent;
    for (unsigned i=0; i<props.memoryTypeCount; ++i)
        if ((req.memoryTypeBits & (1u<<i)) && (props.memoryTypes[i].propertyFlags & host)==host) {
            memory = device->allocateMemoryUnique({req.size,i});
            break;
        }
    if (!memory) throw std::runtime_error("no host coherent storage");
    device->bindBufferMemory(*buffer,*memory,0);
    for (unsigned i=0; i<4; ++i) {
        vk::DescriptorBufferInfo info(*buffer,page*i,page);
        device->updateDescriptorSets(vk::WriteDescriptorSet(set,i,0,1,bindings[i].descriptorType,nullptr,&info),{});
    }
    auto commands = device->createCommandPoolUnique(vk::CommandPoolCreateInfo({},family));
    auto cmd = device->allocateCommandBuffers({*commands,vk::CommandBufferLevel::ePrimary,1})[0];
    cmd.begin(vk::CommandBufferBeginInfo{});
    cmd.bindPipeline(vk::PipelineBindPoint::eCompute,*pipeline);
    cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute,*pipelineLayout,0,set,{});
    cmd.dispatch((count+63)/64,1,1);
    cmd.end();

    rt_scene::SkinnedMesh mesh{};
    mesh.valid = true;
    mesh.indices = {0,1,2};
    for (unsigned i=0; i<count; ++i) {
        mesh.bind.insert(mesh.bind.end(),{float(i),float(i%7),-2.f});
        mesh.weights.insert(mesh.weights.end(),{0.4f,0.6f,0.f});
        mesh.bones.insert(mesh.bones.end(),{0,1,255});
    }
    float rows[][4] = {{0,-1,0,10},{1,0,0,20},{0,0,1,-1},{1,0,0,4},{0,2,0,1},{0,0,1,0}};
    std::vector<float> palette, cpu;
    std::vector<uint32_t> skin;
    if (!rt_scene::PackInfluences(mesh,2,skin)) throw std::runtime_error("weights");
    auto ptr = static_cast<unsigned char*>(device->mapMemory(*memory,0,4*page));
    std::memset(ptr,0,4*page);
    std::memcpy(ptr,mesh.indices.data(),12);
    std::memcpy(ptr+12,mesh.bind.data(),count*12);
    std::memcpy(ptr+12+count*12,skin.data(),count*8);
    const uint32_t constants[] = {count,3,2,0};
    std::memcpy(ptr+3*page,constants,sizeof(constants));
    auto queue=device->getQueue(family,0);
    for (unsigned pose=0; pose<2; ++pose) {
        rows[0][3] += float(pose)*30;
        if (!rt_scene::PackPalette(rows,6,palette) || !rt_scene::PoseSkinned(mesh,rows,6,cpu))
            throw std::runtime_error("palette");
        std::memcpy(ptr+page,palette.data(),palette.size()*4);
        queue.submit(vk::SubmitInfo({}, {}, cmd),{});
        queue.waitIdle();
        for (unsigned i=0; i<cpu.size(); ++i) {
            float actual;
            std::memcpy(&actual,ptr+2*page+i*4,4);
            if (!(std::abs(actual-cpu[i]) < 0.00002f)) throw std::runtime_error("GPU pose differs from CPU");
        }
    }
    device->unmapMemory(*memory);
    std::cout << gpu.getProperties().deviceName.data() << " passed both poses\n";
}

int main(int argc, char** argv)
{
    if (argc!=2) return 1;
    std::ifstream input(argv[1],std::ios::binary|std::ios::ate);
    if (!input || input.tellg()<=0 || input.tellg()%4) return 1;
    std::vector<uint32_t> code(size_t(input.tellg())/4);
    if (!input.seekg(0).read(reinterpret_cast<char*>(code.data()),code.size()*4)) return 1;
    auto instance = vk::createInstanceUnique(vk::InstanceCreateInfo{});
    unsigned tested=0;
    for (auto gpu : instance->enumeratePhysicalDevices()) {
        auto props=gpu.getQueueFamilyProperties();
        for (unsigned i=0; i<props.size(); ++i)
            if (props[i].queueFlags & vk::QueueFlagBits::eCompute) {
                check(gpu,i,code);
                ++tested;
                break;
            }
    }
    return tested ? 0 : 1;
}
