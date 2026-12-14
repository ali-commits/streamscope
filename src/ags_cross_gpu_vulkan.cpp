// SPDX-License-Identifier: MIT
// Cross-GPU present, Vulkan side: copies into the linear images another GPU reads, on the
// copy queue (a transfer-only family, the copy engine, when the device has one), a timeline
// that says when each image is complete, an optional sync_file of that point for the host
// compositor's explicit sync, and timestamps for the once-a-second present log.

#include <array>
#include <cassert>

#include "rendervulkan.hpp"
#include "log.hpp"

static LogScope cross_gpu_log( "cross_gpu" );

#define vk_errorf( res, msg ) cross_gpu_log.errorf( "%s (VkResult: %d)", msg, int( res ) )
// As in rendervulkan.cpp: with the device up, failing these is fatal.
#define vk_check( x ) \
	do \
	{ \
		VkResult check_res = ( x ); \
		if ( check_res != VK_SUCCESS ) \
		{ \
			vk_errorf( check_res, #x " failed!" ); \
			abort(); \
		} \
	} while ( 0 )

namespace
{
	struct CrossGpu_t
	{
		// Frames in flight are bounded by the backend (one pending present), so four
		// command buffers never wait in practice.
		static constexpr uint32_t k_uFrames = 4;

		bool bInit = false;
		bool bFailed = false;

		VkQueue queue = VK_NULL_HANDLE;
		uint32_t uFamily = 0;
		VkCommandPool pool = VK_NULL_HANDLE;
		std::array<VkCommandBuffer, k_uFrames> cmd{};
		std::array<uint64_t, k_uFrames> ulCmdPoint{};
		uint32_t uNextFrame = 0;

		VkSemaphore timeline = VK_NULL_HANDLE;
		uint64_t ulSubmitted = 0;

		// Binary, exportable as a sync_file: one export per submit resets it.
		VkSemaphore exportSemaphore = VK_NULL_HANDLE;
		// A failed export leaves it signalled, and signalling it again is invalid: stop using it.
		bool bExportFailed = false;

		// Four per frame: composite begin and end, copy begin and end.
		VkQueryPool queries = VK_NULL_HANDLE;
		float flPeriodNs = 0.0f;
		uint64_t ulCopyMask = 0, ulCompositeMask = 0; // 0 = no timestamps on that queue
		std::array<bool, k_uFrames> bCompositeTimed{};
		std::array<bool, k_uFrames> bCopyTimed{};
		std::optional<uint32_t> oArmedComposite;
		bool bCompositeBegun = false;
	};

	CrossGpu_t g_CrossGpu;

	uint64_t ValidMask( uint32_t uBits )
	{
		return uBits == 0 ? 0 : uBits >= 64 ? ~0ull : ( ( 1ull << uBits ) - 1 );
	}

	bool SyncFdExportable()
	{
		VkPhysicalDeviceExternalSemaphoreInfo info =
		{
			.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO,
			.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
		};
		VkExternalSemaphoreProperties props =
		{
			.sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES,
		};
		g_device.vk.GetPhysicalDeviceExternalSemaphoreProperties( g_device.physDev(), &info, &props );
		return props.externalSemaphoreFeatures & VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT;
	}
}

bool vulkan_cross_gpu_init( bool bExportSyncFd )
{
	CrossGpu_t &c = g_CrossGpu;
	if ( c.bInit || c.bFailed )
		return c.bInit;
	c.bFailed = true;

	VkDevice device = g_device.device();
	c.queue = g_device.copyQueue();
	c.uFamily = g_device.copyQueueFamily();

	const VkCommandPoolCreateInfo poolInfo =
	{
		.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
		.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
		.queueFamilyIndex = c.uFamily,
	};
	VkResult res = g_device.vk.CreateCommandPool( device, &poolInfo, nullptr, &c.pool );
	if ( res != VK_SUCCESS )
	{
		vk_errorf( res, "cross-GPU: vkCreateCommandPool failed" );
		return false;
	}

	const VkCommandBufferAllocateInfo allocInfo =
	{
		.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
		.commandPool = c.pool,
		.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
		.commandBufferCount = CrossGpu_t::k_uFrames,
	};
	if ( ( res = g_device.vk.AllocateCommandBuffers( device, &allocInfo, c.cmd.data() ) ) != VK_SUCCESS )
	{
		vk_errorf( res, "cross-GPU: vkAllocateCommandBuffers failed" );
		return false;
	}

	VkSemaphoreTypeCreateInfo timelineType =
	{
		.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
		.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
	};
	const VkSemaphoreCreateInfo timelineInfo =
	{
		.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
		.pNext = &timelineType,
	};
	if ( ( res = g_device.vk.CreateSemaphore( device, &timelineInfo, nullptr, &c.timeline ) ) != VK_SUCCESS )
	{
		vk_errorf( res, "cross-GPU: vkCreateSemaphore failed" );
		return false;
	}

	if ( bExportSyncFd && SyncFdExportable() )
	{
		VkExportSemaphoreCreateInfo exportInfo =
		{
			.sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,
			.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
		};
		const VkSemaphoreCreateInfo exportSemaphoreInfo =
		{
			.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
			.pNext = &exportInfo,
		};
		if ( ( res = g_device.vk.CreateSemaphore( device, &exportSemaphoreInfo, nullptr, &c.exportSemaphore ) ) != VK_SUCCESS )
			vk_errorf( res, "cross-GPU: no exportable semaphore" );
	}
	else if ( bExportSyncFd )
		cross_gpu_log.infof( "the device cannot export a sync_file" );

	// Timestamps: optional, for the log only.
	if ( g_device.hostQueryReset() )
	{
		uint32_t uFamilyCount = 0;
		g_device.vk.GetPhysicalDeviceQueueFamilyProperties( g_device.physDev(), &uFamilyCount, nullptr );
		std::vector<VkQueueFamilyProperties> families( uFamilyCount );
		g_device.vk.GetPhysicalDeviceQueueFamilyProperties( g_device.physDev(), &uFamilyCount, families.data() );
		c.ulCopyMask = ValidMask( families[ c.uFamily ].timestampValidBits );
		c.ulCompositeMask = ValidMask( families[ g_device.queueFamily() ].timestampValidBits );

		VkPhysicalDeviceProperties props;
		g_device.vk.GetPhysicalDeviceProperties( g_device.physDev(), &props );
		c.flPeriodNs = props.limits.timestampPeriod;

		const VkQueryPoolCreateInfo queryInfo =
		{
			.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
			.queryType = VK_QUERY_TYPE_TIMESTAMP,
			.queryCount = CrossGpu_t::k_uFrames * 4,
		};
		if ( ( c.ulCopyMask || c.ulCompositeMask ) && g_device.vk.CreateQueryPool( device, &queryInfo, nullptr, &c.queries ) != VK_SUCCESS )
			c.queries = VK_NULL_HANDLE;
	}

	cross_gpu_log.infof( "copy queue family %u (%s), sync_file export %s, GPU timing %s",
		c.uFamily, g_device.hasSeparateCopyQueue() ? "transfer only" : "the composite queue",
		c.exportSemaphore ? "yes" : "no", c.queries ? "yes" : "no" );

	c.bInit = true;
	c.bFailed = false;
	return true;
}

bool vulkan_cross_gpu_exports_sync_fd()
{
	return g_CrossGpu.exportSemaphore != VK_NULL_HANDLE;
}

const char *vulkan_cross_gpu_queue_desc()
{
	return g_device.hasSeparateCopyQueue() ? "transfer" : "general";
}

uint32_t vulkan_cross_gpu_begin_frame()
{
	CrossGpu_t &c = g_CrossGpu;
	const uint32_t uFrame = c.uNextFrame;
	c.uNextFrame = ( c.uNextFrame + 1 ) % CrossGpu_t::k_uFrames;

	// Its command buffer and queries were last used k_uFrames presents ago.
	if ( c.ulCmdPoint[ uFrame ] )
		vulkan_cross_gpu_wait( c.ulCmdPoint[ uFrame ], ~0ull );

	if ( c.queries )
		g_device.vk.ResetQueryPool( g_device.device(), c.queries, uFrame * 4, 4 );
	c.oArmedComposite.reset();
	c.bCompositeBegun = false;
	c.bCompositeTimed[ uFrame ] = false;
	c.bCopyTimed[ uFrame ] = false;
	return uFrame;
}

void vulkan_cross_gpu_arm_composite_timing( uint32_t uFrame )
{
	CrossGpu_t &c = g_CrossGpu;
	if ( c.queries && c.ulCompositeMask )
		c.oArmedComposite = uFrame;
}

void vulkan_cross_gpu_composite_timestamp( CVulkanCmdBuffer *pCmdBuffer, bool bEnd )
{
	CrossGpu_t &c = g_CrossGpu;
	if ( !c.oArmedComposite )
		return;

	const uint32_t uFrame = *c.oArmedComposite;
	if ( !bEnd )
	{
		g_device.vk.CmdWriteTimestamp( pCmdBuffer->rawBuffer(), VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, c.queries, uFrame * 4 + 0 );
		c.bCompositeBegun = true;
		return;
	}

	if ( c.bCompositeBegun )
	{
		g_device.vk.CmdWriteTimestamp( pCmdBuffer->rawBuffer(), VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, c.queries, uFrame * 4 + 1 );
		c.bCompositeTimed[ uFrame ] = true;
	}
	c.bCompositeBegun = false;
	c.oArmedComposite.reset();
}

std::optional<CrossGpuSubmit_t> vulkan_cross_gpu_submit( uint32_t uFrame, gamescope::Rc<CVulkanTexture> pSrc, gamescope::Rc<CVulkanTexture> pDst, std::optional<uint64_t> oWaitCompositeSeq, bool bExportSyncFd )
{
	CrossGpu_t &c = g_CrossGpu;
	assert( c.bInit );
	// A composite that never ran (it failed) must not leave timing armed for another one.
	c.oArmedComposite.reset();
	c.bCompositeBegun = false;

	auto &vk = g_device.vk;
	VkCommandBuffer cmd = c.cmd[ uFrame ];
	const bool bCopy = pSrc != nullptr && pDst != nullptr;

	if ( bCopy )
	{
		vk_check( vk.ResetCommandBuffer( cmd, 0 ) );
		const VkCommandBufferBeginInfo beginInfo =
		{
			.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
			.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
		};
		vk_check( vk.BeginCommandBuffer( cmd, &beginInfo ) );

		const bool bTime = c.queries && c.ulCopyMask;
		if ( bTime )
			vk.CmdWriteTimestamp( cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, c.queries, uFrame * 4 + 2 );

		// Same choice as the composite's barriers.
		const uint32_t uForeign = g_device.supportsModifiers() ? VK_QUEUE_FAMILY_FOREIGN_EXT : VK_QUEUE_FAMILY_EXTERNAL_KHR;
		const VkImageSubresourceRange range =
		{
			.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
			.levelCount = 1,
			.layerCount = 1,
		};

		// The game's buffer comes from its producer; our own device-memory composite needs no
		// transfer (concurrent with the composite queue, and the semaphore orders the writes).
		// The linear image is overwritten whole, so its old contents are discarded.
		std::array<VkImageMemoryBarrier, 2> acquire{};
		uint32_t uAcquire = 0;
		if ( pSrc->externalImage() )
		{
			acquire[ uAcquire++ ] =
			{
				.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
				.srcAccessMask = 0,
				.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
				.oldLayout = VK_IMAGE_LAYOUT_GENERAL,
				.newLayout = VK_IMAGE_LAYOUT_GENERAL,
				.srcQueueFamilyIndex = uForeign,
				.dstQueueFamilyIndex = c.uFamily,
				.image = pSrc->vkImage(),
				.subresourceRange = range,
			};
		}
		acquire[ uAcquire++ ] =
		{
			.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
			.srcAccessMask = 0,
			.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
			.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
			.newLayout = VK_IMAGE_LAYOUT_GENERAL,
			.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
			.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
			.image = pDst->vkImage(),
			.subresourceRange = range,
		};
		vk.CmdPipelineBarrier( cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, uAcquire, acquire.data() );

		const VkImageCopy region =
		{
			.srcSubresource = { .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1 },
			.dstSubresource = { .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1 },
			.extent = { .width = pDst->width(), .height = pDst->height(), .depth = 1 },
		};
		vk.CmdCopyImage( cmd, pSrc->vkImage(), VK_IMAGE_LAYOUT_GENERAL, pDst->vkImage(), VK_IMAGE_LAYOUT_GENERAL, 1, &region );

		// Both go back to the world outside this device: the game's producer and the host compositor.
		std::array<VkImageMemoryBarrier, 2> release{};
		uint32_t uRelease = 0;
		release[ uRelease++ ] =
		{
			.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
			.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
			.dstAccessMask = 0,
			.oldLayout = VK_IMAGE_LAYOUT_GENERAL,
			.newLayout = VK_IMAGE_LAYOUT_GENERAL,
			.srcQueueFamilyIndex = c.uFamily,
			.dstQueueFamilyIndex = uForeign,
			.image = pDst->vkImage(),
			.subresourceRange = range,
		};
		if ( pSrc->externalImage() )
		{
			release[ uRelease++ ] =
			{
				.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
				.srcAccessMask = 0,
				.dstAccessMask = 0,
				.oldLayout = VK_IMAGE_LAYOUT_GENERAL,
				.newLayout = VK_IMAGE_LAYOUT_GENERAL,
				.srcQueueFamilyIndex = c.uFamily,
				.dstQueueFamilyIndex = uForeign,
				.image = pSrc->vkImage(),
				.subresourceRange = range,
			};
		}
		vk.CmdPipelineBarrier( cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, uRelease, release.data() );

		if ( bTime )
		{
			vk.CmdWriteTimestamp( cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, c.queries, uFrame * 4 + 3 );
			c.bCopyTimed[ uFrame ] = true;
		}

		vk_check( vk.EndCommandBuffer( cmd ) );
	}

	const uint64_t ulPoint = ++c.ulSubmitted;

	VkSemaphore waitSemaphore = g_device.scratchTimelineSemaphore();
	const uint64_t ulWaitValue = oWaitCompositeSeq.value_or( 0 );
	const VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;

	const bool bExport = bExportSyncFd && c.exportSemaphore && !c.bExportFailed;
	const std::array<VkSemaphore, 2> signalSemaphores = { c.timeline, c.exportSemaphore };
	const std::array<uint64_t, 2> signalValues = { ulPoint, 0 };

	const VkTimelineSemaphoreSubmitInfo timelineInfo =
	{
		.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
		.waitSemaphoreValueCount = oWaitCompositeSeq ? 1u : 0u,
		.pWaitSemaphoreValues = &ulWaitValue,
		.signalSemaphoreValueCount = bExport ? 2u : 1u,
		.pSignalSemaphoreValues = signalValues.data(),
	};
	const VkSubmitInfo submitInfo =
	{
		.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
		.pNext = &timelineInfo,
		.waitSemaphoreCount = oWaitCompositeSeq ? 1u : 0u,
		.pWaitSemaphores = &waitSemaphore,
		.pWaitDstStageMask = &waitStage,
		.commandBufferCount = bCopy ? 1u : 0u,
		.pCommandBuffers = &cmd,
		.signalSemaphoreCount = bExport ? 2u : 1u,
		.pSignalSemaphores = signalSemaphores.data(),
	};
	VkResult res = vk.QueueSubmit( c.queue, 1, &submitInfo, VK_NULL_HANDLE );
	if ( res != VK_SUCCESS )
	{
		vk_errorf( res, "cross-GPU: vkQueueSubmit failed" );
		// Keep the timeline consistent: nothing will signal this point.
		--c.ulSubmitted;
		return std::nullopt;
	}
	// Also after a signal-only submit: it follows the composite that wrote this frame's queries.
	c.ulCmdPoint[ uFrame ] = ulPoint;

	CrossGpuSubmit_t result{ .ulPoint = ulPoint };
	if ( bExport )
	{
		const VkSemaphoreGetFdInfoKHR fdInfo =
		{
			.sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,
			.semaphore = c.exportSemaphore,
			.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
		};
		if ( ( res = vk.GetSemaphoreFdKHR( g_device.device(), &fdInfo, &result.nSyncFd ) ) != VK_SUCCESS )
		{
			vk_errorf( res, "cross-GPU: vkGetSemaphoreFdKHR failed; the present waits for the GPU from now on" );
			result.nSyncFd = -1;
			c.bExportFailed = true;
		}
	}
	return result;
}

bool vulkan_cross_gpu_wait( uint64_t ulPoint, uint64_t ulTimeoutNs )
{
	const VkSemaphoreWaitInfo waitInfo =
	{
		.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
		.semaphoreCount = 1,
		.pSemaphores = &g_CrossGpu.timeline,
		.pValues = &ulPoint,
	};
	return g_device.vk.WaitSemaphores( g_device.device(), &waitInfo, ulTimeoutNs ) == VK_SUCCESS;
}

uint64_t vulkan_cross_gpu_completed()
{
	uint64_t ulValue = 0;
	if ( g_device.vk.GetSemaphoreCounterValue( g_device.device(), g_CrossGpu.timeline, &ulValue ) != VK_SUCCESS )
		return 0;
	return ulValue;
}

std::optional<uint64_t> vulkan_cross_gpu_gpu_ns( uint32_t uFrame )
{
	CrossGpu_t &c = g_CrossGpu;
	if ( !c.queries || ( !c.bCompositeTimed[ uFrame ] && !c.bCopyTimed[ uFrame ] ) )
		return std::nullopt;

	// Value then availability per query.
	std::array<uint64_t, 8> results{};
	if ( g_device.vk.GetQueryPoolResults( g_device.device(), c.queries, uFrame * 4, 4, sizeof( results ), results.data(), sizeof( uint64_t ) * 2,
		VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT ) < 0 )
		return std::nullopt;

	uint64_t ulNs = 0;
	auto Add = [&]( uint32_t uBegin, uint64_t ulMask ) -> bool
	{
		if ( !results[ uBegin * 2 + 1 ] || !results[ uBegin * 2 + 3 ] )
			return false;
		ulNs += uint64_t( double( ( results[ uBegin * 2 + 2 ] - results[ uBegin * 2 ] ) & ulMask ) * c.flPeriodNs );
		return true;
	};
	if ( c.bCompositeTimed[ uFrame ] && !Add( 0, c.ulCompositeMask ) )
		return std::nullopt;
	if ( c.bCopyTimed[ uFrame ] && !Add( 2, c.ulCopyMask ) )
		return std::nullopt;
	return ulNs;
}
