#include "buffer_pool_manager.h"

/**
 * @brief 从free_list或replacer中得到可淘汰帧页的 *frame_id
 * @param frame_id 帧页id指针,返回成功找到的可替换帧id
 * @return true: 可替换帧查找成功 , false: 可替换帧查找失败
 */
bool BufferPoolManager::find_victim_page(frame_id_t *frame_id)
{

    if (!free_list_.empty())
    {
        *frame_id = free_list_.front();
        free_list_.pop_front();
        return true;
    }
    else
    {
        return replacer_->victim(frame_id);
    }
}

/**
 * @brief 更新页面数据, 为脏页则需写入磁盘，更新page元数据(data, is_dirty, page_id)和page table
 *
 * @param page 写回页指针
 * @param new_page_id 写回页新page_id
 * @param new_frame_id 写回页新帧frame_id
 */
void BufferPoolManager::update_page(Page *page, PageId new_page_id, frame_id_t new_frame_id)
{
    std::scoped_lock lock(latch_);
    if (page->is_dirty_)
    {
        disk_manager_->write_page(page->id_.fd, page->id_.page_no, page->get_data(), PAGE_SIZE);
        page->is_dirty_ = false;
    }
    page_table_.erase(page->id_);
    page->id_ = new_page_id;
    page_table_[new_page_id] = new_frame_id;
    page->reset_memory();
}

/**
 * Fetch the requested page from the buffer pool.
 * 如果页表中存在page_id（说明该page在缓冲池中），并且pin_count++。
 * 如果页表不存在page_id（说明该page在磁盘中），则找缓冲池victim page，将其替换为磁盘中读取的page，pin_count置1。
 * @param page_id id of page to be fetched
 * @return the requested page
 */
Page *BufferPoolManager::fetch_page(PageId page_id)
{
     std::lock_guard<std::mutex> latch_guard(latch_);

    auto it = page_table_.find(page_id);
    if (it != page_table_.end())
    {
        frame_id_t frame_id = it->second;
        pages_[frame_id].pin_count_++;
        replacer_->pin(frame_id);
        return &pages_[frame_id];
    }

    frame_id_t frame_id;
    if (!find_victim_page(&frame_id))
    {
        return nullptr;
    }

    Page &victim_page = pages_[frame_id];
    if (victim_page.is_dirty_)
    {
        disk_manager_->write_page(victim_page.id_.fd, victim_page.id_.page_no, victim_page.get_data(), PAGE_SIZE);
        victim_page.is_dirty_ = false;
    }

    page_table_.erase(victim_page.id_);
    page_table_[page_id] = frame_id;

    victim_page.id_ = page_id;
    disk_manager_->read_page(page_id.fd, page_id.page_no, victim_page.get_data(), PAGE_SIZE);
    victim_page.pin_count_ = 1;
    victim_page.is_dirty_ = false;
    replacer_->pin(frame_id);

    return &victim_page;
}

/**
 * Unpin the target page from the buffer pool. 取消固定pin_count>0的在缓冲池中的page
 * @param page_id id of page to be unpinned
 * @param is_dirty true if the page should be marked as dirty, false otherwise
 * @return false if the page pin count is <= 0 before this call, true otherwise
 */
bool BufferPoolManager::unpin_page(PageId page_id, bool is_dirty)
{
     std::lock_guard<std::mutex> latch_guard(latch_);

    auto it = page_table_.find(page_id);
    if (it == page_table_.end())
    {
        return true;
    }

    frame_id_t frame_id = it->second;
    Page &page = pages_[frame_id];

    if (page.pin_count_ > 0)
    {
        page.pin_count_--;
        if (is_dirty)
        {
            page.is_dirty_ = true;
        }
        if (page.pin_count_ == 0) {
            replacer_->unpin(frame_id);
        }
        return true;
    }

    return true;
}

/**
 * Flushes the target page to disk. 将page写入磁盘；不考虑pin_count
 * @param page_id id of page to be flushed, cannot be INVALID_PAGE_ID
 * @return false if the page could not be found in the page table, true otherwise
 */
bool BufferPoolManager::flush_page(PageId page_id)
{
     std::lock_guard<std::mutex> latch_guard(latch_);

    auto it = page_table_.find(page_id);
    if (it != page_table_.end())
    {
        frame_id_t frame_id = it->second;
        Page &page = pages_[frame_id];
        disk_manager_->write_page(page_id.fd, page_id.page_no, page.get_data(), PAGE_SIZE);
        page.is_dirty_ = false;
        return true;
    }

    return false;
}

/**
 * Creates a new page in the buffer pool. 相当于从磁盘中移动一个新建的空page到缓冲池某个位置
 * @param[out] page_id id of created page
 * @return nullptr if no new pages could be created, otherwise pointer to new page
 */
Page *BufferPoolManager::new_page(PageId *page_id)
{
     std::lock_guard<std::mutex> latch_guard(latch_);

    page_id->page_no = disk_manager_->allocate_page(page_id->fd);
    if (page_id->page_no == INVALID_PAGE_ID)
    {
        return nullptr;
    }

    frame_id_t frame_id;
    if (!free_list_.empty())
    {
        frame_id = free_list_.front();
        free_list_.pop_front();

        Page &victim_page = pages_[frame_id];
        if (victim_page.id_.page_no != INVALID_PAGE_ID) {
            page_table_.erase(victim_page.id_);
        }
        if (victim_page.is_dirty_)
        {
            disk_manager_->write_page(victim_page.id_.fd, victim_page.id_.page_no, victim_page.get_data(), PAGE_SIZE);
            victim_page.is_dirty_ = false;
        }
    }
    else
    {
        if (!replacer_->victim(&frame_id))
        {
            return nullptr;
        }

        Page &victim_page = pages_[frame_id];
        if (victim_page.is_dirty_)
        {
            disk_manager_->write_page(victim_page.id_.fd, victim_page.id_.page_no, victim_page.get_data(), PAGE_SIZE);
            victim_page.is_dirty_ = false;
        }
        page_table_.erase(victim_page.id_);
    }

    Page &new_page = pages_[frame_id];
    new_page.id_ = *page_id;
    new_page.reset_memory();
    new_page.pin_count_ = 1;
    new_page.is_dirty_ = false;
    page_table_[*page_id] = frame_id;

    return &new_page;
}

/**
 * @brief Deletes a page from the buffer pool.
 * @param page_id id of page to be deleted
 * @return false if the page exists but could not be deleted, true if the page didn't exist or deletion succeeded
 */
bool BufferPoolManager::delete_page(PageId page_id)
{
    std::lock_guard<std::mutex> latch_guard(latch_);

    auto it = page_table_.find(page_id);
    if (it == page_table_.end())
    {
        return true;
    }

    frame_id_t frame_id = it->second;
    Page &page = pages_[frame_id];

    if (page.pin_count_ > 0)
    {
        return false;
    }

    page_table_.erase(page_id);
    page.reset_memory();
    page.id_.page_no = INVALID_PAGE_ID;
    free_list_.push_back(frame_id);

    disk_manager_->deallocate_page(page_id.page_no);

    return true;
}

/**
 * @brief Flushes all the pages in the buffer pool to disk.
 *
 * @param fd 指定的diskfile open句柄
 */
void BufferPoolManager::flush_all_pages(int fd)
{
    std::lock_guard<std::mutex> latch_guard(latch_);
    for (auto &entry : page_table_)
    {
        PageId page_id = entry.first;
        if (page_id.fd == fd)
        {
            frame_id_t frame_id = entry.second;
            Page *page = &pages_[frame_id];
            disk_manager_->write_page(page_id.fd, page_id.page_no, page->get_data(), PAGE_SIZE);
            page->is_dirty_ = false;
        }
    }
}