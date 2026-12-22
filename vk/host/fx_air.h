/* ---- Air: things drifting around the camera (air.vert / air.frag): dust billows, dead leaves and bits of dry grass, motes,
   birds. Purely visual and stateless. Drawn over the finished scene colour with alpha blending; the depth buffer is only
   read. cfg air=0..10, HTA_VK_AIR; HTA_VK_AIRTIME: seconds added to the clock (to look at other moments in a replay). */
static VkPipeline g_air_pipe;
static VkPipelineLayout g_air_layout;
static VkDescriptorSet g_air_set;

static void air_init(void)
{
    VkDescriptorType types[2] = {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER};
    VkDescriptorSetLayoutBinding b[2];
    VkDescriptorPoolSize ps[2];
    for (uint32_t i = 0; i < 2; i++) {
        b[i] = (VkDescriptorSetLayoutBinding){i, types[i], 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT};
        ps[i] = (VkDescriptorPoolSize){types[i], 1};
    }
    VkDescriptorSetLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2, .pBindings = b};
    VkDescriptorSetLayout l;
    CHECK(vkCreateDescriptorSetLayout(dev, &lci, NULL, &l));
    VkPushConstantRange pr = {VK_SHADER_STAGE_VERTEX_BIT, 0, 20};
    VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &l,
                                      .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    CHECK(vkCreatePipelineLayout(dev, &pli, NULL, &g_air_layout));
    VkShaderModule vm = load_spv("air.vert.spv"), fm = load_spv("air.frag.spv");
    VkPipelineShaderStageCreateInfo st[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vm, .pName = "main"},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fm, .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vps = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rsci = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL,
                                                   .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1.0f};
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState cba = {.blendEnable = VK_TRUE,
        .srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA, .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, .colorBlendOp = VK_BLEND_OP_ADD,
        .srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO, .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE, .alphaBlendOp = VK_BLEND_OP_ADD,
        .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT};
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &cba};
    VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn};
    VkFormat cfmt = VK_FORMAT_B8G8R8A8_UNORM;
    VkPipelineRenderingCreateInfo pri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &cfmt};
    VkGraphicsPipelineCreateInfo gci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &pri, .stageCount = 2, .pStages = st,
                                        .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vps, .pRasterizationState = &rsci,
                                        .pMultisampleState = &ms, .pColorBlendState = &cb, .pDynamicState = &dy, .layout = g_air_layout};
    CHECK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gci, NULL, &g_air_pipe));
    vkDestroyShaderModule(dev, vm, NULL);
    vkDestroyShaderModule(dev, fm, NULL);
    VkDescriptorPoolCreateInfo dci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 2, .pPoolSizes = ps};
    VkDescriptorPool pool;
    CHECK(vkCreateDescriptorPool(dev, &dci, NULL, &pool));
    VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &l};
    CHECK(vkAllocateDescriptorSets(dev, &ai, &g_air_set));
}

static void fx_air(void)
{
    int level = look_air_level();
    image_t *di = main_ds ? depth_target(main_ds) : NULL;
    if (!level || !color.img || !di || di->w < bb_w || di->h < bb_h || !look_update()) return;
    if (!g_air_pipe) air_init();
    end_pass();
    rt_barrier(VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
               VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
    int timed = g_lt_on > 0 && g_lt_q && getenv("HTA_VK_AIRCOST"); /* timed as the headlight pass (other effects off) */
    if (timed) { vkCmdWriteTimestamp2(fcb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, g_lt_q, 2); g_lt_head = 1; }
    VkImageView dview = rt_depth_view(di);
    to_layout(fcb, di, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    to_layout(fcb, &color, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    VkDescriptorBufferInfo lbi = {g_look_ubo.buf, 0, sizeof(look_params)};
    VkDescriptorImageInfo dii = {rt_sampler(), dview, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet w[2] = {
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_air_set, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &lbi},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_air_set, .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &dii}};
    vkUpdateDescriptorSets(dev, 2, w, 0, NULL);
    VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = color.view, .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {bb_w, bb_h}}, .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca};
    vkCmdBeginRendering(fcb, &ri);
    VkViewport vp = {0, (float)bb_h, (float)bb_w, -(float)bb_h, 0.0f, 1.0f};
    vkCmdSetViewport(fcb, 0, 1, &vp);
    VkRect2D sc = {{0, 0}, {bb_w, bb_h}};
    vkCmdSetScissor(fcb, 0, 1, &sc);
    vkCmdBindPipeline(fcb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_air_pipe);
    vkCmdBindDescriptorSets(fcb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_air_layout, 0, 1, &g_air_set, 0, NULL);
    static float shift = -1e9f;
    if (shift == -1e9f) shift = getenv("HTA_VK_AIRTIME") ? (float)atof(getenv("HTA_VK_AIRTIME")) : 0.0f;
    struct { float hx, hy, time, strength; uint32_t kind; } pc = {1.0f / bb_w, -1.0f / bb_h, g_look.grass[2] + shift, 0.5f + 0.1f * level, 0};
    if (g_dlss_on) { pc.hx += 2.0f * g_jx / bb_w; pc.hy -= 2.0f * g_jy / bb_h; }
    /* birds, dust, leaves, motes; fewer of the last two on low levels */
    float part = level >= 5 ? 1.0f : 0.4f + 0.12f * level;
    const struct { uint32_t kind, verts, count; } d[4] = {{3, 24, 42}, {0, 6, 80}, {1, 6, (uint32_t)(600 * part)}, {2, 6, (uint32_t)(500 * part)}};
    for (int i = 0; i < 4; i++) {
        pc.kind = d[i].kind;
        vkCmdPushConstants(fcb, g_air_layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof pc, &pc);
        vkCmdDraw(fcb, d[i].verts, d[i].count, 0, 0);
    }
    vkCmdEndRendering(fcb);
    if (timed) vkCmdWriteTimestamp2(fcb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, g_lt_q, 3);
}
