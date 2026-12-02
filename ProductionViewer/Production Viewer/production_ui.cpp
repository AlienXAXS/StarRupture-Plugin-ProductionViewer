#include "production_ui.h"
#include "production_data.h"
#include "plugin_images.h"
#include "production_tracker.h"
#include "production_waypoint.h"
#include "production_fields.h"
#include "Plugin Core/Helpers/plugin_helpers.h"
#include "Plugin Core/Config/plugin_config.h"
#include "Plugin Core/Net/production_net.h"

#include "Engine_classes.hpp"
#include "plugin_map.h"
#include "plugin_go_to_item.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cfloat>
#include <cmath>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace ProductionUI
{
	namespace
	{
		// Mirrors ImGuiCol_ values from imgui.h so we don't need to depend on
		// the ImGui headers directly.
		constexpr int ImGuiCol_Button = 21;

		// With the Go to Item plugin, a production row's Go button hands the item
		// and base to it; otherwise Go points our own waypoint at the base. Go to
		// Item's calls are for the game thread only, so the window never makes
		// one: each frame it publishes the item keys it shows and stores a click,
		// and Tick publishes which of those keys Go to Item can take and why a
		// click failed.
		struct GoClick
		{
			std::string itemKey;
			uint64_t baseKey = 0;  // 0 = no click waiting
			uint32_t world = 0;    // g_goWorld when the clicked row was read
		};

		struct GoFailure
		{
			std::string itemKey;
			uint64_t baseKey = 0;  // 0 = nothing failed
			std::string text;
		};

		std::mutex g_goMutex;                        // guards the five below
		std::vector<std::string> g_goWanted;         // item keys of the last frame's production Go buttons
		std::chrono::steady_clock::time_point g_goWantedAt{};
		std::unordered_set<std::string> g_goReady;   // of those, the keys Go to Item can take
		GoClick g_goClick;
		GoFailure g_goFailure;                       // cleared by the next Go to Item click
		std::atomic<uint32_t> g_goWorld{ 0 };        // ResetGo counts it up
		size_t g_goNextCheck = 0;                    // Tick only

		// The window counts as shown while it published keys this recently.
		constexpr std::chrono::milliseconds kGoShownFor{ 1000 };
		// The most shown items Tick asks about in one tick; the rest follow.
		constexpr size_t kGoChecksPerTick = 8;

		// Window callback only: this frame's copy of what Tick published, the keys
		// this frame shows, and g_goWorld as it was when s_cachedItems was read.
		std::unordered_set<std::string> s_goReady;
		GoFailure s_goFailure;
		std::vector<std::string> s_goShownKeys;
		uint32_t s_cachedWorld = 0;

		PanelHandle g_panel = nullptr;
		IPluginSelf* g_self = nullptr;
		std::atomic<bool> g_panelOpen{ false };   // key callback and Tick
		bool g_viewerWasOn = true;     // Tick only

		int s_selectedRangeIndex = 0; // default to "1m"

		// When set, rows expanded to show their base-core breakdown are
		// pinned to the top of their table, regardless of rate/total.
		bool s_keepExpandedAtTop = false;

		// Search bar text (comma-separated, matched against item names in both
		// the Production and Consumption columns).
		char s_searchBuffer[128] = "";

		// How often the item table/graphs are refreshed from ProductionTracker.
		// Rebuilding the snapshot (sorting, copying history vectors, etc.) every
		// frame is wasted work and makes the values jitter; once a second is
		// plenty for production statistics.
		constexpr std::chrono::milliseconds kRefreshInterval{1000};

		ProductionData::Category s_cachedItems;
		std::chrono::steady_clock::time_point s_lastRefreshTime{};
		int s_cachedRangeIndex = -1;

		// Name of the item row hovered in each side panel's table on the
		// previous frame, used to highlight its line in the overview graph.
		// Keyed by the panel's childId.
		std::unordered_map<std::string, std::string> s_hoveredEntryByPanel;

		// Item rows expanded (by clicking) to show their per-base-core
		// breakdown. Keyed by "<tableId>/<item name>".
		std::unordered_map<std::string, bool> s_expandedRows;

		// Returns a cached snapshot of the items for the selected range,
		// refreshing it at most once per kRefreshInterval (or immediately if the
		// selected range has changed).
		const ProductionData::Category& GetCachedItems(ProductionData::TimeRange range, int rangeIndex)
		{
			auto now = std::chrono::steady_clock::now();
			if (rangeIndex != s_cachedRangeIndex || now - s_lastRefreshTime >= kRefreshInterval)
			{
				s_cachedWorld = g_goWorld.load();  // taken before the read
				s_cachedItems = ProductionTracker::GetItemsCategory(range);
				s_cachedRangeIndex = rangeIndex;
				s_lastRefreshTime = now;
			}

			return s_cachedItems;
		}

		// Splits the search box contents on commas into lowercase, trimmed
		// search terms. An item matches if its name contains any one of them.
		std::vector<std::string> ParseSearchTerms(const char* input)
		{
			std::vector<std::string> terms;
			std::string current;

			auto pushTerm = [&terms, &current]()
			{
				size_t begin = current.find_first_not_of(" \t");
				size_t end = current.find_last_not_of(" \t");
				if (begin != std::string::npos)
					terms.push_back(current.substr(begin, end - begin + 1));
				current.clear();
			};

			for (const char* p = input; *p; ++p)
			{
				if (*p == ',')
					pushTerm();
				else
					current += static_cast<char>(std::tolower(static_cast<unsigned char>(*p)));
			}
			pushTerm();

			return terms;
		}

		// True if no search terms are set, or the name contains at least one of them.
		bool MatchesSearch(const std::string& name, const std::vector<std::string>& terms)
		{
			if (terms.empty())
				return true;

			std::string lowerName = name;
			std::transform(lowerName.begin(), lowerName.end(), lowerName.begin(),
				[](unsigned char c) { return static_cast<char>(std::tolower(c)); });

			for (const std::string& term : terms)
				if (!term.empty() && lowerName.find(term) != std::string::npos)
					return true;

			return false;
		}

		// Returns the subset of entries whose name matches the search terms.
		std::vector<ProductionData::Entry> FilterEntries(const std::vector<ProductionData::Entry>& entries,
			const std::vector<std::string>& terms)
		{
			if (terms.empty())
				return entries;

			std::vector<ProductionData::Entry> filtered;
			for (const ProductionData::Entry& entry : entries)
				if (MatchesSearch(entry.name, terms))
					filtered.push_back(entry);

			return filtered;
		}

		// Moves rows expanded in the given table (per s_expandedRows) to the
		// front, preserving the existing relative order otherwise (rate/total
		// descending, as GetItemsCategory already sorted them).
		void SortExpandedToTop(std::vector<ProductionData::Entry>& entries, const std::string& tableId)
		{
			std::stable_partition(entries.begin(), entries.end(),
				[&tableId](const ProductionData::Entry& entry)
				{
					auto it = s_expandedRows.find(tableId + "/" + entry.name);
					return it != s_expandedRows.end() && it->second;
				});
		}

		// Box moving-average over kSmoothing neighbours on each side.
		// Softens per-bucket spikes (e.g. a craft every 2s on 1s buckets)
		// without distorting longer trends.
		constexpr int kSmoothing = 2; // 5-bucket window
		std::array<float, ProductionData::kHistorySamples> SmoothHistory(
			const std::array<float, ProductionData::kHistorySamples>& in)
		{
			std::array<float, ProductionData::kHistorySamples> out{};
			for (int i = 0; i < ProductionData::kHistorySamples; ++i)
			{
				float sum = 0.0f;
				int count = 0;
				for (int j = i - kSmoothing; j <= i + kSmoothing; ++j)
				{
					if (j >= 0 && j < ProductionData::kHistorySamples)
					{
						sum += in[j];
						++count;
					}
				}
				out[i] = count > 0 ? sum / count : 0.0f;
			}
			return out;
		}

		std::string FormatAmount(float value)
		{
			char buf[32];
			if (value >= 1000000.0f)
				snprintf(buf, sizeof(buf), "%.1fM", value / 1000000.0f);
			else if (value >= 1000.0f)
				snprintf(buf, sizeof(buf), "%.1fk", value / 1000.0f);
			else
				snprintf(buf, sizeof(buf), "%.0f", value);
			return buf;
		}

		// ImGuiCol_PlotLines' numeric value has moved between ImGui versions
		// (e.g. tab-bar colors were inserted ahead of it), so resolve it by
		// name at runtime instead of hardcoding an index. Returns -1 if not found.
		int GetPlotLinesColorIndex(IModLoaderImGui* imgui)
		{
			static int s_index = -2;
			if (s_index == -2)
			{
				s_index = -1;
				for (int i = 0; i < 64; ++i)
				{
					const char* name = imgui->GetStyleColorName(i);
					if (name && std::strcmp(name, "PlotLines") == 0)
					{
						s_index = i;
						break;
					}
				}
			}
			return s_index;
		}

		// Label for the start (left edge) of the overview graph's x-axis,
		// describing how far back the selected time range reaches.
		const char* GetRangeStartLabel(ProductionData::TimeRange range)
		{
			switch (range)
			{
				case ProductionData::TimeRange::Minutes1:  return "-1m";
				case ProductionData::TimeRange::Minutes10: return "-10m";
				case ProductionData::TimeRange::Hours1:    return "-1h";
				case ProductionData::TimeRange::All:       return "oldest";
				default: return "";
			}
		}

		// Go through Go to Item. A click is only stored; Tick acts on it.
		void RenderGoToItemButton(IModLoaderImGui* imgui, const std::string& itemKey, const std::string& itemName,
			uint64_t baseKey, const std::string& baseName)
		{
			// The same base can be listed under several expanded items.
			const std::string goId = "Go##goto_" + itemKey + "_" + std::to_string(baseKey);
			if (imgui->SmallButton(goId.c_str()))
			{
				s_goFailure = {};
				std::lock_guard<std::mutex> lock(g_goMutex);
				g_goClick = { itemKey, baseKey, s_cachedWorld };
				g_goFailure = {};
			}
			if (imgui->IsItemHovered())
			{
				std::string goTip = "Tracks " + itemName + " in Go to Item and points to " + baseName;
				if (s_goFailure.baseKey == baseKey && s_goFailure.itemKey == itemKey)
					goTip += "\nNot tracked: " + s_goFailure.text;
				imgui->SetTooltip(goTip.c_str());
			}
		}

		// Go through our own waypoint.
		void RenderWaypointButton(IModLoaderImGui* imgui, const std::string& itemName, uint64_t baseKey, const std::string& baseName)
		{
			// The same base can be listed under several expanded items.
			const std::string goId = "Go##waypoint_" + itemName + "_" + std::to_string(baseKey);
			const bool waypointOn = ProductionWaypoint::IsOn();
			imgui->BeginDisabled(!waypointOn);
			if (imgui->SmallButton(goId.c_str()))
			{
				{
					// The latest click wins over one still waiting for Go to Item.
					std::lock_guard<std::mutex> lock(g_goMutex);
					g_goClick = {};
				}
				ProductionWaypoint::SetTarget(baseKey, baseName);
			}
			imgui->EndDisabled();
			if (!waypointOn)
			{
				imgui->SameLine(0.0f, -1.0f);
				imgui->TextDisabled("(waypoint unavailable)");
			}
		}

		// Renders the scrollable item list: name, history sparkline, running total, rate/min.
		// Returns the name of the entry whose row is currently hovered, or an empty
		// string if none is.
		std::string RenderEntryTable(IModLoaderImGui* imgui, const char* tableId, const std::vector<ProductionData::Entry>& entries)
		{
			if (entries.empty())
			{
				imgui->TextDisabled("No data yet.");
				return {};
			}

			if (!imgui->BeginTable(tableId, 3, 0))
				return {};

			std::string hoveredName;

			constexpr int kColumnFlagsWidthStretch = 1 << 3; // ImGuiTableColumnFlags_WidthStretch
			constexpr int kColumnFlagsWidthFixed = 1 << 4;   // ImGuiTableColumnFlags_WidthFixed

			imgui->TableSetupColumn("Item", kColumnFlagsWidthStretch, 2.0f);
			imgui->TableSetupColumn("History", kColumnFlagsWidthStretch, 2.0f);
			imgui->TableSetupColumn("Rate", kColumnFlagsWidthFixed, 60.0f);
			imgui->TableHeadersRow();

			// 28 px at the default font, growing with the font.
			const float kIconSize = PluginImages::SizeForFont(imgui, PluginImages::kMinSize);
			// As tall as the icon, so the graph shares the row's centre line.
			const float kGraphHeight = kIconSize;

			// ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap
			constexpr int kRowSelectableFlags = (1 << 1) | (1 << 4);
			constexpr int kTableBgTargetRowBg0 = 1;

			constexpr float kBreakdownIndent = 24.0f;

			for (const auto& entry : entries)
			{
				imgui->TableNextRow(0, 0.0f);

				imgui->TableNextColumn();

				// Invisible, full-row selectable used for hover detection and
				// click-to-expand; AllowOverlap lets the icon/text/graph below
				// still render normally.
				const std::string expandKey = std::string(tableId) + "/" + entry.name;
				std::string rowId = "##row_" + entry.name;
				if (imgui->SelectableFull(rowId.c_str(), false, kRowSelectableFlags, 0.0f, kIconSize))
				{
					bool nowExpanded = !s_expandedRows[expandKey];
					s_expandedRows[expandKey] = nowExpanded;

					// With "keep expanded at top" on, expanding this row is
					// about to jump it to the front of the list (next frame's
					// SortExpandedToTop) - scroll up now so the user doesn't
					// lose track of it under their old scroll position.
					if (nowExpanded && s_keepExpandedAtTop)
						imgui->SetScrollY(0.0f);
				}
				if (imgui->IsItemHovered())
				{
					hoveredName = entry.name;
					unsigned int highlightColor = imgui->GetColorU32FromVec4(1.0f, 1.0f, 1.0f, 0.08f);
					imgui->TableSetBgColor(kTableBgTargetRowBg0, highlightColor, -1);
				}
				imgui->SameLine(0.0f, 0.0f);

				PluginImages::Image(imgui, GetHooks(), entry.iconId, kIconSize, kIconSize);
				imgui->SameLine(0.0f, 4.0f);
				imgui->AlignTextToFramePadding();
				imgui->Text(entry.name.c_str());

				imgui->TableNextColumn();
				float graphW, graphH;
				imgui->GetContentRegionAvail(&graphW, &graphH);
				std::string graphId = "##history_" + entry.name;
				auto smoothed = SmoothHistory(entry.historyRatePerMinute);
				imgui->PlotLines(graphId.c_str(), smoothed.data(), static_cast<int>(smoothed.size()), 0, nullptr, 0.0f, FLT_MAX, graphW, kGraphHeight);

				imgui->TableNextColumn();
				std::string rateText = FormatAmount(entry.ratePerMinute) + "/m";
				imgui->AlignTextToFramePadding();
				imgui->Text(rateText.c_str());

				// Per-base-core breakdown, toggled by clicking the row above.
				// Nearest base first (pre-sorted by the tracker).
				if (s_expandedRows[expandKey])
				{
					if (entry.baseBreakdown.empty())
					{
						// Restored all-time totals with no activity yet this
						// session - locations are only known for crafts seen live.
						imgui->TableNextRow(0, 0.0f);
						imgui->TableNextColumn();
						imgui->Indent(kBreakdownIndent);
						imgui->TextDisabled("No location data yet.");
						imgui->Unindent(kBreakdownIndent);
						imgui->TableNextColumn();
						imgui->TableNextColumn();
					}

					for (const auto& base : entry.baseBreakdown)
					{
						imgui->TableNextRow(0, 0.0f);

						imgui->TableNextColumn();
						imgui->Indent(kBreakdownIndent);
						imgui->TextDisabled(base.baseName.c_str());
						imgui->Unindent(kBreakdownIndent);

						imgui->TableNextColumn();
						std::string detailText = FormatAmount(base.total) + " total";
						if (base.distanceMeters >= 0.0f)
						{
							char distance[32];
							snprintf(distance, sizeof(distance), " - %.0fm away", base.distanceMeters);
							detailText += distance;
						}
						imgui->TextDisabled(detailText.c_str());

						// Only known, locatable base cores can be navigated to -
						// "Unknown Location" (baseKey 0) has nothing to point at.
						if (base.baseKey != 0 && base.distanceMeters >= 0.0f)
						{
							// Consumption rows have no itemKey.
							if (!entry.itemKey.empty() && (s_goShownKeys.empty() || s_goShownKeys.back() != entry.itemKey))
								s_goShownKeys.push_back(entry.itemKey);

							imgui->SameLine(0.0f, 8.0f);
							// The one place that picks what Go does: Go to Item where
							// Tick said it can take this item, else our own waypoint.
							if (s_goReady.count(entry.itemKey) != 0)
								RenderGoToItemButton(imgui, entry.itemKey, entry.name, base.baseKey, base.baseName);
							else
								RenderWaypointButton(imgui, entry.name, base.baseKey, base.baseName);
						}

						imgui->TableNextColumn();
						std::string baseRateText = FormatAmount(base.ratePerMinute) + "/m";
						imgui->TextDisabled(baseRateText.c_str());
					}
				}
			}

			imgui->EndTable();
			return hoveredName;
		}

		// Renders one side of the window (Production or Consumption): header,
		// aggregate history graph, and the item table.
		void RenderSidePanel(IModLoaderImGui* imgui, const char* childId, const char* title,
			const std::vector<ProductionData::Entry>& entries, ProductionData::TimeRange range)
		{
			float availX, availY;
			imgui->GetContentRegionAvail(&availX, &availY);

			if (imgui->BeginChild(childId, availX, availY, true))
			{
				imgui->SeparatorText(title);

				// Entry highlighted by hovering its row in the table below, as of last
				// frame. Used to dim the other overview lines and brighten this one.
				const std::string& hoveredEntry = s_hoveredEntryByPanel[childId];

				if (!entries.empty())
				{
					// Pre-compute smoothed per-minute-rate history for every entry once;
					// reused for max-scale, plotting, and hover hit-testing.
					std::vector<std::array<float, ProductionData::kHistorySamples>> smoothed;
					smoothed.reserve(entries.size());
					for (const auto& entry : entries)
						smoothed.push_back(SmoothHistory(entry.historyRatePerMinute));

					// Shared scale across all overlaid lines so they're visually comparable.
					float maxValue = 0.0f;
					for (const auto& sh : smoothed)
						for (float v : sh)
							maxValue = (std::max)(maxValue, v);
					if (maxValue <= 0.0f)
						maxValue = 1.0f;

					float graphW, graphH;
					imgui->GetContentRegionAvail(&graphW, &graphH);
					constexpr float kOverviewGraphHeight = 150.0f;

					constexpr int kColFrameBg = 7;
					int colPlotLines = GetPlotLinesColorIndex(imgui);

					// Overlaid plot rect, captured from the first line so the rest can be
					// drawn at the same screen position (and so we can hit-test hover).
					float rectMinX = 0.0f, rectMinY = 0.0f, rectMaxX = 0.0f, rectMaxY = 0.0f;

					for (size_t i = 0; i < entries.size(); ++i)
					{
						const ProductionData::Entry& entry = entries[i];
						bool first = (i == 0);

						float hue = entries.size() > 1 ? static_cast<float>(i) / static_cast<float>(entries.size()) : 0.0f;

						// Dim every line except the one hovered in the table, which is
						// drawn brighter and fully opaque so it stands out.
						float value = 0.95f;
						float alpha = 1.0f;
						if (!hoveredEntry.empty())
						{
							bool isHovered = entry.name == hoveredEntry;
							value = isHovered ? 1.0f : 0.5f;
							alpha = isHovered ? 1.0f : 0.25f;
						}

						float r, g, b;
						imgui->ColorConvertHSVtoRGB(hue, 0.65f, value, &r, &g, &b);

						int pushedColors = 0;
						if (!first)
						{
							imgui->PushStyleColor(kColFrameBg, 0.0f, 0.0f, 0.0f, 0.0f);
							imgui->SetCursorScreenPos(rectMinX, rectMinY);
							++pushedColors;
						}
						if (colPlotLines >= 0)
						{
							imgui->PushStyleColor(colPlotLines, r, g, b, alpha);
							++pushedColors;
						}

						std::string graphId = "##overview_" + entry.name;
						imgui->PlotLines(graphId.c_str(), smoothed[i].data(), static_cast<int>(smoothed[i].size()),
							0, nullptr, 0.0f, maxValue, graphW, kOverviewGraphHeight);

						if (first)
						{
							imgui->GetItemRectMin(&rectMinX, &rectMinY);
							imgui->GetItemRectMax(&rectMaxX, &rectMaxY);
						}

						if (pushedColors > 0)
							imgui->PopStyleColor(pushedColors);
					}

					// Hover the overview graph to see which item a line belongs to.
					if (imgui->IsMouseHoveringRect(rectMinX, rectMinY, rectMaxX, rectMaxY, true))
					{
						float mouseX, mouseY;
						imgui->GetMousePos(&mouseX, &mouseY);

						float width = rectMaxX - rectMinX;
						float height = rectMaxY - rectMinY;
						if (width > 0.0f && height > 0.0f)
						{
							float xFrac = std::clamp((mouseX - rectMinX) / width, 0.0f, 1.0f);
							float yFrac = std::clamp((mouseY - rectMinY) / height, 0.0f, 1.0f);

							int sampleIndex = static_cast<int>(xFrac * (ProductionData::kHistorySamples - 1) + 0.5f);
							float valueAtMouse = maxValue * (1.0f - yFrac);

							const ProductionData::Entry* closest = nullptr;
							float closestDist = FLT_MAX;
							for (size_t ei = 0; ei < entries.size(); ++ei)
							{
								float dist = std::fabs(smoothed[ei][sampleIndex] - valueAtMouse);
								if (dist < closestDist)
								{
									closestDist = dist;
									closest = &entries[ei];
								}
							}

							if (closest)
								imgui->SetTooltip(closest->name.c_str());
						}
					}

					// Axis labels, overlaid on top of the graph corners.
					constexpr float kAxisLabelPadding = 4.0f;
					float textHeight = imgui->GetTextLineHeight();

					// Y-axis max, top-left.
					imgui->SetCursorScreenPos(rectMinX + kAxisLabelPadding, rectMinY + kAxisLabelPadding);
					imgui->TextDisabled(FormatAmount(maxValue).c_str());

					// X-axis range start, bottom-left.
					imgui->SetCursorScreenPos(rectMinX + kAxisLabelPadding, rectMaxY - textHeight - kAxisLabelPadding);
					imgui->TextDisabled(GetRangeStartLabel(range));

					// X-axis "now", bottom-right.
					const char* nowLabel = "now";
					float nowW, nowH;
					imgui->CalcTextSize(nowLabel, &nowW, &nowH, false, -1.0f);
					imgui->SetCursorScreenPos(rectMaxX - nowW - kAxisLabelPadding, rectMaxY - textHeight - kAxisLabelPadding);
					imgui->TextDisabled(nowLabel);
				}
				else
				{
					imgui->TextDisabled("No graph data yet.");
				}

				imgui->Separator();

				std::string tableId = std::string(childId) + "_table";
				s_hoveredEntryByPanel[childId] = RenderEntryTable(imgui, tableId.c_str(), entries);
			}
			imgui->EndChild();
		}

		// Draws the multiplayer status line. Returns false when there is nothing
		// worth drawing below it — on a client with no server feed the tables
		// would otherwise sit empty with no explanation of why.
		bool RenderNetStatus(IModLoaderImGui* imgui)
		{
			const ProductionNet::SessionRole role = ProductionNet::GetRole();
			if (role != ProductionNet::SessionRole::RemoteClient)
				return true;

			const ProductionNet::WaitReason reason = ProductionNet::GetWaitReason();
			const float age = ProductionNet::GetDataAgeSeconds();

			if (reason == ProductionNet::WaitReason::None)
			{
				char status[96];
				snprintf(status, sizeof(status), "Live from the server - updated %.0fs ago",
					age < 0.0f ? 0.0f : age);
				imgui->TextDisabled(status);
				return true;
			}

			imgui->TextDisabled(ProductionNet::WaitReasonText(reason));

			// A stale link still has the last known numbers, and they're more
			// use than a blank panel — keep drawing them, just flagged.
			return reason == ProductionNet::WaitReason::LinkStale;
		}

		// Top-level render callback registered with the panel.
		void RenderProductionWindow(IModLoaderImGui* imgui)
		{
			if (!ProductionViewerFields::Viewer.On())
			{
				imgui->TextDisabled("The Production Viewer window is unavailable.");
				return;
			}

			// Time range selector
			const auto& ranges = ProductionData::GetTimeRanges();
			for (size_t i = 0; i < ranges.size(); ++i)
			{
				bool selected = static_cast<int>(i) == s_selectedRangeIndex;
				if (selected)
					imgui->PushStyleColor(ImGuiCol_Button, 0.85f, 0.55f, 0.10f, 1.0f);

				if (imgui->Button(ranges[i].label))
					s_selectedRangeIndex = static_cast<int>(i);

				if (selected)
					imgui->PopStyleColor(1);

				if (i + 1 < ranges.size())
					imgui->SameLine(0.0f, 4.0f);
			}

			imgui->SameLine(0.0f, 16.0f);
			imgui->Checkbox("Always keep expanded items at the top", &s_keepExpandedAtTop);

			imgui->Separator();

			if (!RenderNetStatus(imgui))
				return;

			s_goShownKeys.clear();
			{
				std::lock_guard<std::mutex> lock(g_goMutex);
				s_goReady = g_goReady;
				s_goFailure = g_goFailure;
			}

			const auto& items = GetCachedItems(ranges[s_selectedRangeIndex].value, s_selectedRangeIndex);
			std::vector<std::string> searchTerms = ParseSearchTerms(s_searchBuffer);
			std::vector<ProductionData::Entry> production = FilterEntries(items.production, searchTerms);
			std::vector<ProductionData::Entry> consumption = FilterEntries(items.consumption, searchTerms);

			if (s_keepExpandedAtTop)
			{
				SortExpandedToTop(production, "ProductionViewer_ProductionPanel_table");
				SortExpandedToTop(consumption, "ProductionViewer_ConsumptionPanel_table");
			}

			float availX, availY;
			imgui->GetContentRegionAvail(&availX, &availY);
			float searchBarHeight = imgui->GetFrameHeightWithSpacing();
			float contentHeight = availY - searchBarHeight;
			if (contentHeight < 0.0f)
				contentHeight = 0.0f;

			if (imgui->BeginChild("ProductionViewer_Content", availX, contentHeight, false))
			{
				if (imgui->BeginTable("ProductionViewer_Columns", 2, 0))
				{
					imgui->TableNextRow(0, 0.0f);

					imgui->TableNextColumn();
					RenderSidePanel(imgui, "ProductionViewer_ProductionPanel", "Production", production, ranges[s_selectedRangeIndex].value);

					imgui->TableNextColumn();
					RenderSidePanel(imgui, "ProductionViewer_ConsumptionPanel", "Consumption", consumption, ranges[s_selectedRangeIndex].value);

					imgui->EndTable();
				}
			}
			imgui->EndChild();

			{
				std::lock_guard<std::mutex> lock(g_goMutex);
				g_goWanted.swap(s_goShownKeys);
				g_goWantedAt = std::chrono::steady_clock::now();
			}

			imgui->Separator();
			imgui->SetNextItemWidth(-1.0f);
			imgui->InputTextWithHint("##ProductionViewer_Search", "Search items (comma-separated, e.g. wolf,tube,ore)",
				s_searchBuffer, sizeof(s_searchBuffer));
		}

		// Drops the waiting click and what was published. g_goMutex is held.
		void ForgetGoLocked()
		{
			g_goReady.clear();
			g_goClick = {};
			g_goFailure = {};
		}

		// Game thread. Asks Go to Item which shown items it can take and acts on a
		// waiting click. Nothing is called while no production row with a Go button
		// is shown. One tick costs at most one GetIfOn, kGoChecksPerTick CanTrack
		// and, for a click, TrackItem and then SelectSource or ResultToString.
		void TickGo()
		{
			GoClick click;
			std::vector<std::string> check;
			{
				std::lock_guard<std::mutex> lock(g_goMutex);
				// Base keys come from the base cores; our waypoint is not needed.
				if (g_goWanted.empty() || std::chrono::steady_clock::now() - g_goWantedAt >= kGoShownFor ||
					!ProductionViewerFields::BaseCores.On())
				{
					ForgetGoLocked();
					return;
				}

				for (auto it = g_goReady.begin(); it != g_goReady.end();)
				{
					const bool shown = std::find(g_goWanted.begin(), g_goWanted.end(), *it) != g_goWanted.end();
					it = shown ? std::next(it) : g_goReady.erase(it);
				}

				const size_t count = (std::min)(kGoChecksPerTick, g_goWanted.size());
				for (size_t i = 0; i < count; ++i)
					check.push_back(g_goWanted[g_goNextCheck++ % g_goWanted.size()]);
				click = std::exchange(g_goClick, {});
			}

			// Taken again on every tick and never kept: GoToItem can be unloaded
			// between ticks. Our lock is not held across a call into it.
			const GoToItemApi* api = GoToItem::GetIfOn();
			if (!api)
			{
				std::lock_guard<std::mutex> lock(g_goMutex);
				ForgetGoLocked();
				return;
			}

			std::vector<std::pair<std::string, bool>> answers;
			for (std::string& itemKey : check)
			{
				const int32_t can = api->CanTrack(itemKey.c_str());
				answers.emplace_back(std::move(itemKey), can == GOTO_OK || can == GOTO_NO_LOCATION_YET);
			}

			bool clickDone = false;
			GoFailure failure;
			if (click.baseKey != 0 && click.world == g_goWorld.load())
			{
				clickDone = true;
				const int32_t tracked = api->TrackItem(click.itemKey.c_str());
				if (tracked < GOTO_OK)
				{
					// A copy: the text lives in GoToItem.dll.
					const char* reason = api->ResultToString(tracked);
					failure = { click.itemKey, click.baseKey, reason ? reason : "" };
				}
				else
				{
					// Go to Item keeps a pick for a base it has not seen yet; the
					// nearest base stands in until that one appears.
					const int32_t selected = api->SelectSource(click.itemKey.c_str(), click.baseKey);
					if (selected < GOTO_OK)
					{
						const char* reason = api->ResultToString(selected);
						failure = { click.itemKey, click.baseKey, reason ? reason : "" };
					}
					else
					{
						// One click, one marker.
						ProductionWaypoint::Clear();
					}
				}
			}

			std::lock_guard<std::mutex> lock(g_goMutex);
			for (auto& [itemKey, can] : answers)
			{
				if (can)
					g_goReady.insert(std::move(itemKey));
				else
					g_goReady.erase(itemKey);
			}
			if (clickDone)
				g_goFailure = std::move(failure);
		}

		void OnPanelClosed(PanelHandle handle)
		{
			LOG_DEBUG("ProductionUI: OnPanelClosed (handle=%p, ours=%s)", handle, handle == g_panel ? "yes" : "no");

			if (handle == g_panel)
				g_panelOpen = false;
		}

		void OnToggleKey(EModKey key, EModKeyEvent event)
		{
			LOG_DEBUG("ProductionUI: OnToggleKey (key=%u, event=%u)", static_cast<unsigned>(key), static_cast<unsigned>(event));

			if (event != EModKeyEvent::Pressed || !ProductionViewerFields::Viewer.On())
				return;

			if (!g_self || !g_self->hooks->UI || !g_panel)
			{
				LOG_DEBUG("ProductionUI: OnToggleKey ignored (self=%s, UI=%s, panel=%s)",
					g_self ? "yes" : "no",
					(g_self && g_self->hooks->UI) ? "yes" : "no",
					g_panel ? "yes" : "no");
				return;
			}

			if (g_panelOpen)
			{
				// OnPanelClosed will update g_panelOpen.
				g_self->hooks->UI->SetPanelClose(g_panel);
			}
			else
			{
				// One atomic read of the loader's UI state, no UObject access.
				IPluginGameMenu* menu = g_self->hooks->GameMenu;
				if (!menu || !(menu->GetUIState() & PLUGIN_UI_IN_GAMEPLAY))
				{
					LOG_DEBUG("ProductionUI: OnToggleKey ignored (not in ChimeraMain map)");
					return;
				}

				g_self->hooks->UI->SetPanelOpen(g_panel);
				g_panelOpen = true;
			}

			LOG_DEBUG("ProductionUI: panel toggled (now %s)", g_panelOpen ? "open" : "closed");
		}
	}

	void Init(IPluginSelf* self)
	{
		g_self = self;

		if (!self->hooks->UI)
		{
			LOG_WARN("UI hooks unavailable (server/generic build) - Production Viewer window not registered");
			return;
		}

		static PluginPanelDesc desc = { "Production Viewer", "Production Statistics", &RenderProductionWindow };
		g_panel = self->hooks->UI->RegisterPanel(&desc);

		LOG_DEBUG("ProductionUI: RegisterPanel returned handle=%p", g_panel);

		self->hooks->UI->RegisterOnPanelWindowClosed(&OnPanelClosed);

		if (self->hooks->Input)
		{
			const char* toggleKey = ProductionViewerConfig::Config::GetToggleKey();
			LOG_DEBUG("ProductionUI: registering toggle keybind '%s'", toggleKey);
			self->hooks->Input->RegisterKeybindByName(toggleKey, EModKeyEvent::Pressed, &OnToggleKey);
		}
		else
		{
			LOG_DEBUG("ProductionUI: Input hooks unavailable - toggle keybind not registered");
		}

		LOG_INFO("Production Viewer window registered");
	}

	void Tick()
	{
		const bool on = ProductionViewerFields::Viewer.On();
		if (g_viewerWasOn && !on && g_self && g_self->hooks->UI && g_panel)
		{
			g_self->hooks->UI->SetPanelClose(g_panel);
			g_panelOpen = false;
		}
		g_viewerWasOn = on;

		TickGo();
	}

	void ResetGo()
	{
		std::lock_guard<std::mutex> lock(g_goMutex);
		++g_goWorld;
		g_goWanted.clear();
		ForgetGoLocked();
	}

	void Shutdown(IPluginSelf* self)
	{
		if (!self->hooks->UI)
		{
			g_self = nullptr;
			return;
		}

		if (self->hooks->Input)
		{
			const char* toggleKey = ProductionViewerConfig::Config::GetToggleKey();
			LOG_DEBUG("ProductionUI: unregistering toggle keybind '%s'", toggleKey);
			self->hooks->Input->UnregisterKeybindByName(toggleKey, EModKeyEvent::Pressed, &OnToggleKey);
		}

		self->hooks->UI->UnregisterOnPanelWindowClosed(&OnPanelClosed);

		if (g_panel)
		{
			self->hooks->UI->UnregisterPanel(g_panel);
			g_panel = nullptr;
		}

		ResetGo();
		g_panelOpen = false;
		g_self = nullptr;
	}
}
