# D0 實卡作業手冊 — NOT YET RUN

**這份手冊是未演練計畫，不是執行指令。** 目前沒有可安裝的宿主 app、有效簽署或已驗證的 entitlement；原型不得當作安全驅動。此回合沒有碰卡、安裝、載入、變更 SIP／developer mode 或執行 probe。

1. owner 先安排可停機的測試機、備份與還原方案，確認 OS／DriverKit 版本、Apple 現行的簽署與 entitlement 規則。先確認 Apple 開發者帳號裡有沒有 "DriverKit PCI (development)"；有就先在 SIP 開著時試 development 簽署（能否載入未查證）。不行或沒有時才決定是否接受關閉 SIP（可能還有 AMFI）的風險；不接受就停止。來源見 d0-spec.zh-TW.md 的 Entitlements 一節。取得合適的開發者簽章與 profile，驗證 PCI entitlement 格式、user-client entitlement 與 system-extension 宿主 app；目前檔案只是草稿。
2. 擬定並驗證 TinyGPU 的停用與回復計畫，再停止其使用者與 server、避免自動重啟；由 owner 確認 TinyGPU dext 不再佔用或匹配該卡，並記錄原狀。兩個 dext 匹配相同 PCI function 時不可假設兩者能同時取得獨占 Open；實際競爭、匹配優先序與安全切換尚未驗證。不要靠強殺或反覆拔插嘗試；本計畫沒有已驗證的切換命令。
3. 走 development entitlement 時先不改 SIP；走關閉 SIP 的路時，依 Apple 當時文件由 owner 決定 SIP 設定與 `systemextensionsctl developer on`。用簽署正確的宿主 app 提交／啟用，完成系統設定的批准對話框並確認唯一匹配的 service。若批准、簽署、配對或獨占狀態不明，停止；不要讓兩個 driver 同時操作。
4. **D0a 先行**：卡上沒有其他工作、DMA 安全狀態已確認後，先驗證 PCI_COMMAND bus master 為 0。owner 明確設定 `ICUDA_D0_REAL_OK=1` 才可執行已簽署 probe；它讀 `PMC_BOOT_0` 並建立唯讀 BAR0 映射但不解參考映射。與已知 3060 記錄比較；記錄 vendor/device、讀值、PCI_COMMAND 前後、時間及系統日誌。設定不對、讀值全 1、無法確認 master 或任何 DART fault／異常即停止。唯讀 MMIO 本身亦可能有副作用。
5. 不要在此版啟用 bus master 或配置 DMA。D0b 目前只有純軟體順序測試，沒有 DMA；在另有實作、完整審查與測試計畫前，不可把它當成上卡故障測試。之後另行測量 register read，才與 TinyGPU 的 8.4 µs 基準比較（`docs/roadmap.md` 的 D0 列）。
6. 撤銷測試須由 owner 使用經驗證的宿主 app／Apple 流程停用與移除擴充，回復原先 SIP／developer mode、TinyGPU 與服務設定，確認原有路徑正常。保留日誌；若系統失去回應、DART fault、裝置消失、停止無法驗證或出現殘留 dext，不反覆拔插，改按事前復原計畫停機處理。

待 Apple 或實卡回答：PCI entitlement 與 profile 精確格式及核發；服務註冊、user-client 配對與簽署是否可用；兩個 personality 競爭的實際結果與可逆切換；Start/Stop／拔除時 config 可達性、映射撤銷與資源回收；不啟用 DMA 的晶片讀取與效能；是否存在重列舉 instance leak；有 DMA 時讀回與完成映射的實際時序及安全性。
