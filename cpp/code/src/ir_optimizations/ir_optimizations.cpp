#include "ir_optimizations/ir_optimizations.hpp"

#include "ir/ir_types.hpp"
#include "ir/ir_views.hpp"
#include "util/catalog.hpp"

#include <memory>
#include <ranges>
#include <deque>
#include <unordered_set>
#include <vector>

void placeSemiJoins(PlanNode* node, std::set<BaseType::Table> tablesNeededLater) {
    if (!node) return;

    // Tables this node needs (input and output columns are the same, doesn't matter which one we traverse)
    std::set<BaseType::Table> tablesThisNode;
    for (const BaseType::TableColumn& col : node->irData.inputColumns) {
        tablesThisNode.insert(col.table);
    }

    // If encountering join
    if (auto joinV = node->irData.get_view_if<JoinView>()) {
        bool innerTableNeededLater = tablesNeededLater.contains(joinV->inner().table);
        bool outerTableNeededLater = tablesNeededLater.contains(joinV->outer().table);

        // If only one table needed later
        if (!(innerTableNeededLater && outerTableNeededLater)) {

            const BaseType::TableColumn& colToDiscard = innerTableNeededLater ? joinV->outer() : joinV->inner();

            // If column is unique - Continue only if it is unique and therefore only severs as filter and does not multiply any rows
            if (Catalog::isUnique(colToDiscard.table.name, colToDiscard.columnName)) {
                IrData semiJoinData = SemiJoinView::create(node->irData);
                SemiJoinView semiJoinV(semiJoinData);

                // Swap inner and outer, if inner is the one needed later
                // (inputColumns, outputCols and children must stay aligned)
                if (innerTableNeededLater && !outerTableNeededLater) {
                    std::swap(semiJoinV.inner(), semiJoinV.outer());
                    std::swap(semiJoinV.innerOut(), semiJoinV.outerOut());
                    std::swap(node->children[0], node->children[1]);
                    // Position operands stay in their slots; move their value-input associations.
                    semiJoinData.valuePosMap.clear();
                    for (const auto& [valueIndex, positionIndex] : node->irData.valuePosMap) {
                        const size_t swappedIndex = valueIndex == 0 ? 1 : valueIndex == 1 ? 0 : valueIndex;
                        semiJoinData.valuePosMap.emplace(swappedIndex, positionIndex);
                    }
                }
                node->irData = semiJoinData;
            }
        }
    }

    // Add tables of this node to tables needed later
    tablesNeededLater.insert(tablesThisNode.begin(), tablesThisNode.end());


    // RECURSE
    for (const auto& child : node->children) {
        placeSemiJoins(child.get(), tablesNeededLater);
    }

}

void mergeSortIntoGroupIfSubset(std::shared_ptr<PlanNode>* node_ptr) {
    if (!node_ptr || !*node_ptr) return;
    std::shared_ptr<PlanNode> node = *node_ptr;

    // If sort with group as child
    if (auto sortV = node->irData.get_view_if<SortOrderView>()) {
        for (const auto& child : node->children) {
            if (auto groupV = child->irData.get_view_if<GroupView>()) {
                // Check if input sort subset input group
                bool isSubset = true;
                std::set<BaseType::TableColumn> groupInputsSet(child->irData.inputColumns.begin(), child->irData.inputColumns.end());
                std::set<BaseType::TableColumn> sortInputsSet(node->irData.inputColumns.begin(), node->irData.inputColumns.end());
                for (const auto& sortInput : sortV->sortCols()) {
                    if (!groupInputsSet.contains(sortInput)) {
                        isSubset = false;
                        break;
                    }
                }
                // Change order of input cols grouping and set sort orders
                if (isSubset) {
                    // Take input cols and sort orders of sort
                    auto newGroupInputs = sortV->sortCols();
                    std::vector<bool> sortOrders = sortV->orderDescriptions()
                                                    | std::views::transform([](const BaseType::OrderDescription& desc) { return desc.orderType; })
                                                    | std::ranges::to<std::vector>();
                    // Add remaining cols from grouping
                    for (const auto& groupInput : groupV->groupingCols()) {
                        if (!sortInputsSet.contains(groupInput)) {
                            newGroupInputs.push_back(groupInput);
                            sortOrders.push_back(true);
                        }
                    }
                    // Update grouping
                    groupV->groupingCols() = newGroupInputs;
                    groupV->sortOrders() = sortOrders;

                    // Delete sort
                    *node_ptr = child;
                }
            }
        }
    }
    // ### RECURSE ###
    for (auto& child : node->children) {
        mergeSortIntoGroupIfSubset(&child);
    }
}

int moveAggIntoGroup(PlanNode* node) {
    if (!node) return 0;

    int aggCount = 0;

    // ### RECURSE ###
    for (const auto& child : node->children) {
        aggCount += moveAggIntoGroup(child.get());
    }

    // Count aggregation
    if (node->irData.is<AggOp>()) {
        ++aggCount;
    }
    // Remove aggregation if it is a single one and it is a sum
    // Assumes aggregation as child of grouping
    else if (node->irData.is<GroupOp>() && aggCount == 1) {
        GroupView groupV(node->irData);

        // Find aggregation children of grouping
        for (auto& child : node->children) {
            if (auto aggV = child->irData.get_view_if<AggView>()) {
                if (aggV->aggFunc() == AggFunc::AGG_SUM) {
                    // Put aggregation info into group
                    groupV.setAgg(aggV->colToAgg(), aggV->aggResultCol());
                    // Delete Aggregation
                    child = child->children[0];
                }
            }
        }
    }
    // Handling subqueries (aggregations scoped to selection above)
    else if (node->irData.is<SelectOp>()) {
        aggCount = 0;
    }

    return aggCount;
}

namespace {

    int detFilterColIdx(const BaseType::TableColumn& idxCol, const std::shared_ptr<PlanNode>& node) {

        // Is not join (semi joins also have two outputs aligned with two children)
        if (!node->irData.is<JoinOp>() && !node->irData.is<SemiJoinOp>())
            return 0;

        // Is join and has column as output
        if (node->irData.outputCols[0].table == idxCol.table)
            return 0;
        else if (node->irData.outputCols[1].table == idxCol.table)
            return 1;

        // BFS for usage of table that our column is based on
        int idx; // to determine innerCol or outerCol - is inherited downwards
        PlanNode* cur_node;
        std::deque<std::pair<int, PlanNode*>> bfsQueue;
        std::unordered_set<const PlanNode*> visited;

        // Add children to the queue
        PlanNode* child_ptr;
        
        // Push back left child
        if (node->irData.valuePosMap.contains(0)) {
            int inputColIdx = node->irData.valuePosMap.at(0);
            child_ptr = node->children[inputColIdx].get();
        }
        else {
            child_ptr = node->children[0].get();
        }
        bfsQueue.push_back({0, child_ptr});

        // Push back right child
        if (node->irData.valuePosMap.contains(1)) {
            int inputColIdx = node->irData.valuePosMap.at(1);
            child_ptr = node->children[inputColIdx].get();
        }
        else {
            child_ptr = node->children[1].get();
        }
        bfsQueue.push_back({1, child_ptr});

        while (!bfsQueue.empty()) {
            idx = bfsQueue.front().first;
            cur_node = bfsQueue.front().second;
            bfsQueue.pop_front();

            if (visited.count(cur_node)) continue;
            visited.insert(cur_node);

            // Need to find the the table of our column further down the tree
            for (const auto& outCol : cur_node->irData.outputCols) {
                if (outCol.table == idxCol.table) {
                    return idx;
                }
            }

            // bfs
            for (const auto& child : cur_node->children) {
                bfsQueue.push_back({idx, child.get()});
            }
        }
        return 0;
    }

}

namespace {
    template<typename C, typename K>
    std::optional<size_t> containerVectorContains(const C& mapVec, const K& key) {
        for (size_t i = 0; i < mapVec.size(); i++) {
            if (mapVec[i].count(key)) return i;
        }
        return std::nullopt;
    }


    std::shared_ptr<PlanNode> createMatNode(const BaseType::TableColumn& idxCol, const BaseType::TableColumn& filterCol, const BaseType::TableColumn& outputCol, const std::shared_ptr<PlanNode>& idxChild, const std::shared_ptr<PlanNode>& filterChild, bool outputsPosList) {
        std::shared_ptr<PlanNode> matNode = std::make_shared<PlanNode>();
        matNode->irData = MaterializeView::create(idxCol, filterCol, outputCol, outputsPosList);
        matNode->children.push_back(idxChild);
        matNode->children.push_back(filterChild);
        return matNode;
    }
}


LateMaterializationData putLateMaterialization(std::shared_ptr<PlanNode> node, std::set<BaseType::TableColumn> columnsNeededLater, const std::vector<BaseType::TableColumn>& inputOfParent) {
    if (!node) return LateMaterializationData();

    // For fetch nodes just set column names and collect tables below - nothing else
    if (auto fetchV = node->irData.get_view_if<FetchView>()) {
        if (fetchV->wasTableBaseNode()) {
            for (auto& fetchCol : inputOfParent) {
                if (fetchCol.table.name == fetchV->inputCol().table.name) {
                    fetchV->inputCol().columnName = fetchCol.columnName;
                    fetchV->outputCol().columnName = fetchCol.columnName;                    
                }
            }
            // Add the table of this node to tables below
            return {std::set<BaseType::Table>{fetchV->inputCol().table}, {}, {{fetchV->outputCol(), node}}};
        }
        return LateMaterializationData{{}, {}, {{fetchV->outputCol(), node}}};
    }
    
    // Tables below this node (for each sub branch)
    std::vector<std::set<BaseType::Table>> tablesBelow; 

    // Container for materialized values provided by all direct children
    std::map<BaseType::TableColumn, std::shared_ptr<PlanNode>> curMat;
    
    // Latest position lists generated/updated at this node.
    std::map<BaseType::Table, std::shared_ptr<PlanNode>> curPos;
    
    // Include columns of parent into columnsNeededLater
    columnsNeededLater.insert(inputOfParent.begin(), inputOfParent.end());
    
    std::vector<std::map<BaseType::Table, std::shared_ptr<PlanNode>>> prevPosVec;
    std::vector<std::map<BaseType::TableColumn, std::shared_ptr<PlanNode>>> prevMatVec;
    
    // 1. Retrieve materializations and position lists from children
    for (const auto& child : node->children) {
        
        // ##### RECURSION HERE ######
        auto [tablesBelowChild, prevPos, prevMat] = putLateMaterialization(child, columnsNeededLater, node->irData.inputColumns);
        tablesBelow.push_back(tablesBelowChild);
        prevPosVec.push_back(prevPos);
        prevMatVec.push_back(prevMat);
    }

    // 2. Wire children
    node->children = {};
    size_t inputColIdx = 0;
    size_t posListIdx = node->irData.inputColumns.size();
    std::vector<std::shared_ptr<PlanNode>> posListChildren;
    std::vector<BaseType::TableColumn> posListCols;
    for (auto& inputCol : node->irData.inputColumns) {

        // Have previous mat for this col
        if (auto idx = containerVectorContains(prevMatVec, inputCol)) {
            const std::shared_ptr<PlanNode>& matChild = prevMatVec[*idx].at(inputCol);
            if (matChild->irData.is<FetchOp>()) {
                inputCol.isBaseColumn = true;
            }
            node->children.push_back(matChild);
        }

        // Use previous pos list for that col
        else if (auto idx = containerVectorContains(prevPosVec, inputCol.table)) {

            // Create fetch node for the column the operator (e.g./i.e. join) will materialize internally
            std::shared_ptr<PlanNode> fetchNode = std::make_shared<PlanNode>();
            fetchNode->irData = FetchView::create(inputCol, false);
            
            // Get pos list node
            const std::shared_ptr<PlanNode>& latestPosListNode = prevPosVec[*idx].at(inputCol.table);
            
            // Get pos list column
            auto colHasTable = [&inputCol] (BaseType::TableColumn col) { return col.table == inputCol.table; };
            BaseType::TableColumn prevPosListCol = *(latestPosListNode->irData.outputCols | std::views::filter(colHasTable)).begin();
            
            if (node->irData.ableConsumePosList) {
                
                // Register data nodes
                node->children.push_back(fetchNode);
                inputCol.isBaseColumn = true;
                
                // Register pos list nodes and cols
                posListChildren.push_back(latestPosListNode);
                posListCols.push_back(prevPosListCol);

                // Update mapping from value columns to their position lists
                node->irData.valuePosMap[inputColIdx] = posListIdx;
                posListIdx++;
            }
            else {

                const BaseType::TableColumn& idxCol = inputCol;                                     // input col to materialize
                const BaseType::TableColumn& filterCol = prevPosListCol;                            // latest pos list column
                const BaseType::TableColumn& outputCol = inputCol;                                  // input col of/for this node
                const std::shared_ptr<PlanNode>& idxChild = fetchNode;                              // node for the fetched data col
                const std::shared_ptr<PlanNode>& filterChild = latestPosListNode;                   // latest pos list node
                bool matNodeOutputsPosList = false;                                                 // as we are generating mat data for this node
                
                std::shared_ptr<PlanNode> matNode = createMatNode(idxCol, filterCol, outputCol, idxChild, filterChild, matNodeOutputsPosList);
                MaterializeView(matNode->irData).idxCol().isBaseColumn = true;

                node->children.push_back(matNode);
                
                prevMatVec[*idx][inputCol] = matNode;
            }
        }
        // This should never happen
        else {
            std::cout << "Error: Column " << inputCol.table.name << "." << inputCol.columnName << " required but not found in materialization process (matType: late)." << std::endl;
        }
        inputColIdx++;
    }
    // Append pos list cols and children to node
    node->irData.inputColumns.insert(node->irData.inputColumns.end(), posListCols.begin(), posListCols.end());
    node->children.insert(node->children.end(), posListChildren.begin(), posListChildren.end());

    // 3. Update matData and pos lists
    // 3a. Reuse previous pos lists and mata data
    if (!node->irData.outputsPosList) {
        for (auto& prevPos : prevPosVec)
            curPos.merge(prevPos);
        
        for (auto& prevMat : prevMatVec)
            curMat.merge(prevMat);
    }
    // 3b. Update previous pos list and mata data
    else {

        auto filterColFor = [&](size_t childIdx) -> const BaseType::TableColumn& {
            bool perChild = node->irData.is<JoinOp>() || node->irData.is<SemiJoinOp>();
            return node->irData.outputCols[perChild ? childIdx : 0];
        };

        for (const auto& laterCol : columnsNeededLater) {
            
            // Update previous materialization, if column is result of map or aggregation
            bool isAggOrMapMatData = laterCol.table.name == "AGG" || laterCol.table.name == "MAP";
            std::optional<size_t> prevMatVecIdx = containerVectorContains(prevMatVec, laterCol);
            if (prevMatVecIdx && isAggOrMapMatData) {

                // Create Materialize Node updating materialization
                const BaseType::TableColumn& idxCol = laterCol;                                     // mat data to be updated
                const BaseType::TableColumn& filterCol = filterColFor(*prevMatVecIdx);      // correct filter column this node
                const BaseType::TableColumn& outputCol = laterCol;                                  // keep data column name
                const std::shared_ptr<PlanNode>& idxChild = prevMatVec[*prevMatVecIdx][laterCol];   // find mat data child
                const std::shared_ptr<PlanNode>& filterChild = node;                                // updating filter node is current node
                bool matNodeOutputsPosList = false;                                                 // as we are updating prev mat data
                
                curMat[laterCol] = createMatNode(idxCol, filterCol, outputCol, idxChild, filterChild, matNodeOutputsPosList);
            }
            
            // Update a previous position list, if exists
            else if (auto prevPosVecIdx = containerVectorContains(prevPosVec, laterCol.table)) {
                if (curPos.contains(laterCol.table)) continue;
                std::shared_ptr<PlanNode> prevPosListNode = prevPosVec[*prevPosVecIdx][laterCol.table];

                auto colHasTable = [&laterCol] (BaseType::TableColumn col) { return col.table == laterCol.table; };

                // Create Materialize Node updating materialization
                const BaseType::TableColumn& idxCol = *(prevPosListNode->irData.outputCols | std::views::filter(colHasTable)).begin(); // column with correct table
                const BaseType::TableColumn& filterCol = filterColFor(*prevPosVecIdx);   // correct filter column this node
                const BaseType::TableColumn& outputCol = laterCol;                                  // keep data column name
                const std::shared_ptr<PlanNode>& idxChild = prevPosListNode;                        // update previous pos list
                const std::shared_ptr<PlanNode>& filterChild = node;                                // updating filter node is current node
                bool matNodeOutputsPosList = true;                                                  // as we are updating prev pos list
                
                curPos[laterCol.table] = createMatNode(idxCol, filterCol, outputCol, idxChild, filterChild, matNodeOutputsPosList);
            }
            // Save this position list of no previous pos list exists
            else if (containerVectorContains(tablesBelow, laterCol.table)) {
                if (curPos.contains(laterCol.table)) continue;
                curPos[laterCol.table] = node;
            }
        }
    }

    // Remember children of the node that provided value/materialized data
    if (node->irData.outputsMatVals) {            
        if (auto groupV = node->irData.get_view_if<GroupView>()) {
            if (groupV->aggResultCol())
                curMat[*groupV->aggResultCol()] = node;
        }
        else {
            curMat[node->irData.outputCols[0]] = node;
        }
    }

    // Merge all Tables
    std::set<BaseType::Table> allTables;
    for (const auto& tableSet : tablesBelow)
        allTables.insert(tableSet.begin(), tableSet.end());

    return LateMaterializationData{allTables, curPos, curMat};
}

LateMaterializationData putLateMaterializationParental(PlanNode* node, std::set<BaseType::TableColumn> columnsNeededLater, const std::vector<BaseType::TableColumn>& inputOfParent) {
    if (!node) return LateMaterializationData();
    
    // Tables below this node (union of tables found below all children)
    std::set<BaseType::Table> allTablesBelow; 

    // Add columns needed by this node to columns needed later
    columnsNeededLater.insert(node->irData.inputColumns.begin(), node->irData.inputColumns.end());

    // Container for materialized values provided by all direct children
    std::map<BaseType::TableColumn, std::shared_ptr<PlanNode>> curMat;

    // Latest position lists generated/updated at this node. NOTE: At the moment the parent will update a table position list only ONCE for all children
    std::map<BaseType::Table, std::shared_ptr<PlanNode>> curPos;

    // Generate materialize nodes (bottom up)
    for (const auto& child : node->children) {

        // ##### RECURSION HERE ######
        LateMaterializationData matData = putLateMaterializationParental(child.get(), columnsNeededLater, node->irData.inputColumns);
        std::set<BaseType::Table> tablesBelowChild = matData.tablesBelow;
        
        // REMOVING MERGES REMOVES CRASHES???
        // Previous position lists available (collected from children, possibly updated here)
        std::map<BaseType::Table, std::shared_ptr<PlanNode>> pPos = matData.previousPositionlists;
        std::map<BaseType::TableColumn, std::shared_ptr<PlanNode>> prevMat = matData.previousMaterialValues;

        BaseType::TableColumn filterCol;

        // Still maintain pos list and mats if not affected by this node 
        // (There are nodes that output both matVals and posList)
        if (!child->irData.outputsPosList) {
            curPos.merge(pPos);
            curMat.merge(prevMat);
        }
        
        // Create or update materialization if child outputs position list
        if (child->irData.outputsPosList) {

            // Only update columns needed later
            for (const auto& laterCol : columnsNeededLater) {

                // Possibly update previous materialization, if column is result of map or aggregation
                bool isAggOrMapMatData = laterCol.table.name == "AGG" || laterCol.table.name == "MAP";
                if (prevMat[laterCol] && isAggOrMapMatData) {
                                            
                    // Find filter col in current child (in case it has multiple outputs)
                    int idx = detFilterColIdx(laterCol, child);
                    filterCol = child->irData.outputCols[idx];
                    
                    // Create Materialize Node updating materialization
                    std::shared_ptr<PlanNode> matNode = std::make_shared<PlanNode>();
                    bool matNodeOutputsPosList = false;
                    matNode->irData = MaterializeView::create(laterCol, filterCol, laterCol, matNodeOutputsPosList);
                    
                    // Left child: Previous Materialization to be updated as left child (source/columnNeededLater)
                    matNode->children.push_back(prevMat[laterCol]);
                    // PositionList output by child, updating the previous position list
                    matNode->children.push_back(child);
                    
                    curMat[laterCol] = matNode;
                }

                // Update position lists of this table if table below
                else if (tablesBelowChild.contains(laterCol.table)) {

                    // Update postion list if there was no position list update by any of the children yet (TODO several children want to update because same table at several leaves)
                    if (!curPos[laterCol.table]) {

                        // If there is an existing position list, that this child updates 
                        if (auto& prevPosListNode = pPos[laterCol.table]) {

                            // Find filter col in current child (in case it has multiple outputs)
                            int idx = detFilterColIdx(laterCol, child);
                            filterCol = child->irData.outputCols[idx]; 
                            
                            // Find previous position list col
                            auto colHasTable = [&laterCol] (BaseType::TableColumn col) { return col.table == laterCol.table; };
                            BaseType::TableColumn prevPosListCol = *(prevPosListNode->irData.outputCols | std::views::filter(colHasTable)).begin();
                            
                            // Create Materialize Node
                            std::shared_ptr<PlanNode> matNode = std::make_shared<PlanNode>();
                            bool matNodeOutputsPosList = true;
                            matNode->irData = MaterializeView::create(prevPosListCol, filterCol, laterCol, matNodeOutputsPosList);

                            // Left child: Previous position list to be updated as left child (source/columnNeededLater)
                            matNode->children.push_back(prevPosListNode);
                            // PositionList output by child, updating the previous position list
                            matNode->children.push_back(child);

                            // Set this materialization as the most recent one
                            curPos[laterCol.table] = matNode;
                        }

                        // If this is the first position list on that table
                        else {
                            // Save position list
                            curPos[laterCol.table] = child;
                        }
                    }
                }
            }
        }
        // Remember children of the node that provided value/materialized data
        if (child->irData.outputsMatVals) {            
            if (auto groupV = child->irData.get_view_if<GroupView>()) {
                if (groupV->aggResultCol())
                    curMat[*groupV->aggResultCol()] = child;
            }
            else {
                curMat[child->irData.outputCols[0]] = child;
            }
        }
        allTablesBelow.merge(tablesBelowChild);
    }

    // The node is a leafnode (a table node)
    if (auto fetchV = node->irData.get_view_if<FetchView>()) {
        if (fetchV->wasTableBaseNode()) {
            // Set column names (TableBaseNode did not have any)
            for (auto& fetchCol : inputOfParent) {
                if (fetchCol.table.name == fetchV->inputCol().table.name) {
                    fetchV->inputCol().columnName = fetchCol.columnName;
                    fetchV->outputCol().columnName = fetchCol.columnName;                    
                }
            }
            // Add the table of this node to tables below
            allTablesBelow.insert(fetchV->inputCol().table);
        }
    }
    // Rewire children if not leaf node
    else {
        node->children = {};

        // If node is able to directly consume PosList
        if (node->irData.ableConsumePosList) {

            std::vector<std::shared_ptr<PlanNode>> posListChildren;
            std::vector<BaseType::TableColumn> posListCols;

            size_t posListIdx = node->irData.inputColumns.size();

            for (size_t inputColIdx = 0; inputColIdx < node->irData.inputColumns.size(); ++inputColIdx) {
                auto& idxCol = node->irData.inputColumns[inputColIdx];
                
                // If we already have materialized data available and node can consume it
                // TODO will there every be a node that can not consume mat data??
                if (auto matChild = curMat[idxCol]) {
                    node->children.push_back(matChild);
                    // Flag input column as base column, if coming from fetch node
                    if (matChild->irData.is<FetchOp>()) {
                        idxCol.isBaseColumn = true;
                    }
                }
                // Provide position list, along with base column that is to be materialized
                else {
                    // We need to fetch the column we want to materialize the data inside of the join on
                    std::shared_ptr<PlanNode> fetchNode = std::make_shared<PlanNode>();
                    fetchNode->irData = FetchView::create(idxCol, false);
                    node->children.push_back(fetchNode);
                    idxCol.isBaseColumn = true;
                    
                    // Add the most recent position list as a child and input column
                    if (const auto& latestPosListNode = curPos[idxCol.table]) {
                        posListChildren.push_back(latestPosListNode);
                        
                        // Get filter col and push back
                        auto colHasTable = [&idxCol] (BaseType::TableColumn col) { return col.table == idxCol.table; };
                        BaseType::TableColumn prevPosListCol = *(latestPosListNode->irData.outputCols | std::views::filter(colHasTable)).begin();
                        prevPosListCol.isBaseColumn = false;
                        posListCols.push_back(prevPosListCol);
                        
                        // Update mapping from value columns to their position lists
                        node->irData.valuePosMap[inputColIdx] = posListIdx;
                        posListIdx++;
                    }
                }
            }

            // Add all position lists as children 
            node->children.insert(node->children.end(), posListChildren.begin(), posListChildren.end());
            // Add all position list columns 
            node->irData.inputColumns.insert(node->irData.inputColumns.end(), posListCols.begin(), posListCols.end());
        }
        // If requires matVals
        else {
            // Provide all materializations needed
            for (auto& idxCol : node->irData.inputColumns) {
                
                // Set most recent materialization of children as column
                if (const auto& matChild = curMat[idxCol]) {
                    node->children.push_back(matChild);

                    // Flag input column as base column, if coming from fetch node
                    if (matChild->irData.is<FetchOp>()) {
                        idxCol.isBaseColumn = true;
                    }
                }
                
                // Check if there is a position list we materialized on 
                else if (const auto& latestPosListNode = curPos[idxCol.table]) {
                    
                    // Fetch Column needed
                    std::shared_ptr<PlanNode> fetchNode = std::make_shared<PlanNode>();
                    fetchNode->irData = FetchView::create(idxCol, false);

                    // Find previous position list col
                    auto colHasTable = [&idxCol] (BaseType::TableColumn col) { return col.table == idxCol.table; };
                    BaseType::TableColumn prevPosListCol = *(latestPosListNode->irData.outputCols | std::views::filter(colHasTable)).begin();
                    
                    // Materialize latest position list on it
                    std::shared_ptr<PlanNode> matNode = std::make_shared<PlanNode>();
                    bool matNodeOutputsPosList = false;
                    matNode->irData = MaterializeView::create(idxCol, prevPosListCol, idxCol, matNodeOutputsPosList);
                    matNode->children.push_back(fetchNode);
                    matNode->children.push_back(latestPosListNode);
                    
                    // Flag index column as base column, becaus freshly retrieved
                    MaterializeView(matNode->irData).idxCol().isBaseColumn = true;
                    
                    // Make this input for child
                    node->children.push_back(matNode);

                    // Register as Materialization
                    curMat[idxCol] = matNode;
                } 
                // This should not happen
                else {
                    std::cout << "Error: Column " << idxCol.table.name << "." << idxCol.columnName << " required but not found in materialization process (matType: late)." << std::endl;
                }
            }
        }
    }
    return LateMaterializationData{allTablesBelow, curPos, curMat};
}

LateMaterializationData putLateMaterializationHybrid(PlanNode* node, std::set<BaseType::TableColumn> columnsNeededLater, const std::vector<BaseType::TableColumn>& inputOfParent) {
    if (!node) return LateMaterializationData();
    
    // Tables below this node (union of tables found below all children)
    std::set<BaseType::Table> allTablesBelow; 

    // Add columns needed by this node to columns needed later
    columnsNeededLater.insert(node->irData.inputColumns.begin(), node->irData.inputColumns.end());

    // Container for materialized values provided by all direct children
    std::map<BaseType::TableColumn, std::shared_ptr<PlanNode>> curMat;

    // Latest position lists generated/updated at this node. NOTE: At the moment the parent will update a table position list only ONCE for all children
    std::map<BaseType::Table, std::shared_ptr<PlanNode>> curPos;

    // Generate materialize nodes (bottom up)
    for (const auto& child : node->children) {

        // ##### RECURSION HERE ######
        LateMaterializationData matData = putLateMaterializationHybrid(child.get(), columnsNeededLater, node->irData.inputColumns);
        std::set<BaseType::Table> tablesBelowChild = matData.tablesBelow;
        
        // REMOVING MERGES REMOVES CRASHES???
        // Previous position lists available (collected from children, possibly updated here)
        std::map<BaseType::Table, std::shared_ptr<PlanNode>> pPos = matData.previousPositionlists;
        std::map<BaseType::TableColumn, std::shared_ptr<PlanNode>> prevMat = matData.previousMaterialValues;

        BaseType::TableColumn filterCol;

        // Still maintain pos list and mats if not affected by this node 
        // (There are nodes that output both matVals and posList)
        if (!child->irData.outputsPosList) {
            curPos.merge(pPos);
            curMat.merge(prevMat);
        }
        
        // Create or update materialization if child outputs position list
        if (child->irData.outputsPosList) {

            // Only update columns needed later
            for (const auto& laterCol : columnsNeededLater) {

                // Possibly update previous materialization, if
                // - column is result of map or aggregation or,
                // - only column of table
                bool isAggOrMapMatData = laterCol.table.name == "AGG" || laterCol.table.name == "MAP";
                bool isOnlyColumnOfTableNeededLater = std::ranges::count(columnsNeededLater, laterCol.table, &BaseType::TableColumn::table) == 1;
                if (prevMat[laterCol] && (isAggOrMapMatData || isOnlyColumnOfTableNeededLater)) {
                                            
                    // Find filter col in current child (in case it has multiple outputs)
                    int idx = detFilterColIdx(laterCol, child);
                    filterCol = child->irData.outputCols[idx];
                    
                    // Create Materialize Node updating materialization
                    std::shared_ptr<PlanNode> matNode = std::make_shared<PlanNode>();
                    bool matNodeOutputsPosList = false;
                    matNode->irData = MaterializeView::create(laterCol, filterCol, laterCol, matNodeOutputsPosList);
                    
                    // Left child: Previous Materialization to be updated as left child (source/columnNeededLater)
                    matNode->children.push_back(prevMat[laterCol]);
                    // PositionList output by child, updating the previous position list
                    matNode->children.push_back(child);
                    
                    curMat[laterCol] = matNode;
                }

                // Update position lists of this table if table below
                else if (tablesBelowChild.contains(laterCol.table)) {

                    // Update postion list if there was no position list update by any of the children yet (TODO several children want to update because same table at several leaves)
                    if (!curPos[laterCol.table]) {

                        // If there is an existing position list, that this child updates 
                        if (auto& prevPosListNode = pPos[laterCol.table]) {

                            // Find filter col in current child (in case it has multiple outputs)
                            int idx = detFilterColIdx(laterCol, child);
                            filterCol = child->irData.outputCols[idx]; 
                            
                            // Find previous position list col
                            auto colHasTable = [&laterCol] (BaseType::TableColumn col) { return col.table == laterCol.table; };
                            BaseType::TableColumn prevPosListCol = *(prevPosListNode->irData.outputCols | std::views::filter(colHasTable)).begin();
                            
                            // Create Materialize Node
                            std::shared_ptr<PlanNode> matNode = std::make_shared<PlanNode>();
                            bool matNodeOutputsPosList = true;
                            matNode->irData = MaterializeView::create(prevPosListCol, filterCol, laterCol, matNodeOutputsPosList);

                            // Left child: Previous position list to be updated as left child (source/columnNeededLater)
                            matNode->children.push_back(prevPosListNode);
                            // PositionList output by child, updating the previous position list
                            matNode->children.push_back(child);

                            // Set this materialization as the most recent one
                            curPos[laterCol.table] = matNode;
                        }

                        // If this is the first position list on that table
                        else {
                            // Save position list
                            curPos[laterCol.table] = child;
                        }
                    }
                }
            }
        }
        // Remember children of the node that provided value/materialized data
        if (child->irData.outputsMatVals) {            
            if (auto groupV = child->irData.get_view_if<GroupView>()) {
                if (groupV->aggResultCol())
                    curMat[*groupV->aggResultCol()] = child;
            }
            else {
                curMat[child->irData.outputCols[0]] = child;
            }
        }
        allTablesBelow.merge(tablesBelowChild);
    }

    // The node is a leafnode (a table node)
    if (auto fetchV = node->irData.get_view_if<FetchView>()) {
        if (fetchV->wasTableBaseNode()) {
            // Set column names (TableBaseNode did not have any)
            for (auto& fetchCol : inputOfParent) {
                if (fetchCol.table.name == fetchV->inputCol().table.name) {
                    fetchV->inputCol().columnName = fetchCol.columnName;
                    fetchV->outputCol().columnName = fetchCol.columnName;                    
                }
            }
            // Add the table of this node to tables below
            allTablesBelow.insert(fetchV->inputCol().table);
        }
    }
    // Rewire children if not leaf node
    else {
        node->children = {};
        
        // Provide all materializations needed
        for (auto& idxCol : node->irData.inputColumns) {
            // Set most recent materialization of children as column
            if (const auto& matChild = curMat[idxCol]) {
                node->children.push_back(matChild);

                // Flag input column as base column, if coming from fetch node
                if (matChild->irData.is<FetchOp>()) {
                    idxCol.isBaseColumn = true;
                }
            }
            
            // Check if there is a position list we materialized on 
            else if (const auto& latestPosListNode = curPos[idxCol.table]) {
                
                // Fetch Column needed
                std::shared_ptr<PlanNode> fetchNode = std::make_shared<PlanNode>();
                fetchNode->irData = FetchView::create(idxCol, false);

                // Find previous position list col
                auto colHasTable = [&idxCol] (BaseType::TableColumn col) { return col.table == idxCol.table; };
                BaseType::TableColumn prevPosListCol = *(latestPosListNode->irData.outputCols | std::views::filter(colHasTable)).begin();
                
                // Materialize latest position list on it
                std::shared_ptr<PlanNode> matNode = std::make_shared<PlanNode>();
                bool matNodeOutputsPosList = false;
                matNode->irData = MaterializeView::create(idxCol, prevPosListCol, idxCol, matNodeOutputsPosList);
                matNode->children.push_back(fetchNode);
                matNode->children.push_back(latestPosListNode);

                // Flag index column as base column, becaus freshly retrieved
                MaterializeView(matNode->irData).idxCol().isBaseColumn = true;                
                
                // Make this input for child
                node->children.push_back(matNode);

                // Register as Materialization
                curMat[idxCol] = matNode;
            } 
            // This should not happen
            else {
                std::cout << "Error: Column " << idxCol.table.name << "." << idxCol.columnName << " required but not found in materialization process (matType: late-hybrid)." << std::endl;
            }
        }
    }
    return LateMaterializationData{allTablesBelow, curPos, curMat};
}

namespace {
    void grandChildrenOptimizationSub(PlanNode* node, std::set<PlanNode*>& visited) {
        // Using convention that if materialize then: 
        // - node->children[0] = idxChild
        // - node->children[1] = filterChild
        
        if (!node) return;
        if (visited.contains(node)) return;
        visited.insert(node);

        // ### RECURSE ###
        for (const auto& child : node->children) {
            grandChildrenOptimizationSub(child.get(), visited);
        }

        if (node->irData.is<MatOp>()) {
            // std::cout << "isMatOp" << std::endl;
        }

        // This node is a materialize node that outputs a materialized values
        bool isMatDataNode = node->irData.is<MatOp>() && node->irData.outputsMatVals;

        if (!isMatDataNode) return;

        // The filter child is materialization that outputs a position list
        const auto filterChild = node->children[1]; // never define references on things you want to change later!
        bool filterChildIsMatPosListNode = filterChild->irData.is<MatOp>() && filterChild->irData.outputsPosList;

        if (filterChildIsMatPosListNode) {

            // Look at grandchildren of index child
            const auto& childrenOfFilterFilterChild = filterChild->children[1]->children;
            auto& idxColOrigNode = node->irData.get_view_if<MaterializeView>()->idxCol();
            for (const auto& childOfFilterFilterChild : childrenOfFilterFilterChild) {

                // Possibly rewire if outputs matdata
                if (childOfFilterFilterChild->irData.outputsMatVals) {

                    // If filterGrandChildIdxChild is grouping outputting an aggregation
                    if (auto groupV = childOfFilterFilterChild->irData.get_view_if<GroupView>()) {
                        if (const auto* aggResultCol = groupV->aggResultCol()) {

                            // If the aggregation being output is the column this node needs 
                            if (*aggResultCol == idxColOrigNode) {

                                MaterializeView matV(node->irData);

                                // Make this child of filter-filter-child outputting materialized values the index child 
                                node->children[0] = childOfFilterFilterChild;
                                matV.idxCol() = *aggResultCol;
                                
                                // Reuse filter information of filter child for this node
                                node->children[1] = filterChild->children[1];
                                matV.filterCol() = filterChild->irData.get_view_if<MaterializeView>()->filterCol();

                                return;
                            }
                        }
                    }

                    // Any other Node that outputs materialized values
                    else {
                        for (const auto& outCol : childOfFilterFilterChild->irData.outputCols) {
                            
                            // If we found a filter grandchild that outputs materialized values of the column this node needs
                            if (outCol == idxColOrigNode) {

                                MaterializeView matV(node->irData);

                                // Make this child of filter-filter-child outputting materialized values the index child 
                                node->children[0] = childOfFilterFilterChild;
                                matV.idxCol() = outCol;

                                // Reuse filter information of filter child for this node
                                node->children[1] = filterChild->children[1];
                                matV.filterCol() = filterChild->irData.get_view_if<MaterializeView>()->filterCol();

                                return;
                            }
                        }
                    }
                }
            }
        }
    }
}



void grandChildrenOptimization(PlanNode* node) {
    std::set<PlanNode*> visited;
    grandChildrenOptimizationSub(node, visited);
}
