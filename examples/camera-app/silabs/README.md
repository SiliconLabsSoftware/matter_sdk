


1. Make sure raspberry pi camera is installed properly
2. Edit the config.txt under /boot/firmware/config.txt to enable the camera by adding the following lines
3. Install the following packages on your ubuntu installation : 
    sudo apt install gstreamer1.0-tools gstreamer1.0-plugins-base \
                 gstreamer1.0-plugins-good gstreamer1.0-plugins-bad \
                 gstreamer1.0-plugins-ugly gstreamer1.0-libcamera ffmpeg v4l-utils libcamera-ipa libcamera-v4l2        

4. Verify that the snapshot works : 
gst-launch-1.0 -e libcamerasrc ! video/x-raw,width=1280,height=720   ! identity eos-after=30 ! videoconvert ! jpegenc   ! multifilesink location=snap.jpg max-files=1


5. Start the chip-camera-app with libcamerify ./chip-camera-app --camera-video-device video0
