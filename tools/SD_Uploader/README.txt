SD 圖片上傳工具

修正先前傳輸過快導致 Mega Serial 接收緩衝區溢位的問題。
新版採 512 bytes 區塊傳輸；Arduino 每區塊寫入 SD 後回傳 K，電腦收到 K 才送下一區塊。
完成後 Arduino 會重新開啟 BG.BMP，驗證檔案大小及 BM 標頭。
本資料夾的 upload_bmp.py 會上傳同目錄中的 BG.BMP。

操作：
1. SD 卡插在 LCD 模組 SD 插槽。
2. 燒錄 01_SD_Uploader/01_SD_Uploader.ino 到 Arduino Mega 2560。
3. 關閉 Arduino Serial Monitor，不能同時占用 COM 埠。
4. 安裝：py -m pip install pyserial
5. 在本資料夾執行：py upload_bmp.py COM10（COM10 改成實際埠號）
6. 必須看到 DONE 460854 及 Success。
7. 再燒錄專案的 main/main.ino，主程式會從 SD 卡根目錄讀取 BG.BMP。

BMP：480x320、24-bit、未壓縮 Windows BMP。SD 卡使用 FAT16/FAT32。
若再次上傳，重新燒錄 uploader sketch 或按 Mega RESET 後再執行 Python。
